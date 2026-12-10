# SPDX-License-Identifier: MIT
"""Comprehensive unit & integration tests for tools/boot_entry/macos26_stub_builder.py."""

from __future__ import annotations

import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import plistlib
import re
import stat
import struct
import subprocess
import sys
import threading
import zipfile

import pytest

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import macos26_stub_builder as sb


# ---------------------------------------------------------------------------
# Test Helpers: Synthetic UDIF DMG, HPKE-v1 Envelope, Real AEA1 & HTTP Server
# ---------------------------------------------------------------------------


def make_udif_dmg_bytes(payload_size: int = 8192) -> bytes:
    """Create a minimal valid UDIF DMG payload with a 512-byte 'koly' trailer at EOF-512."""
    body = b"ASIWIN_UDIF_PAYLOAD_" * (payload_size // 20 + 1)
    body = body[:payload_size]
    trailer = bytearray(512)
    trailer[0:4] = b"koly"
    struct.pack_into(">II", trailer, 4, 4, 512)  # version=4, header_size=512
    struct.pack_into(">Q", trailer, 492, max(1, payload_size // 512))  # sector_count
    return body + bytes(trailer)


def hpke_seal_aes_key(recipient_pem: bytes, sym_key: bytes) -> tuple[bytes, bytes]:
    """RFC 9180 HPKE-v1 Sender (DHKEM(P-256, HKDF-SHA256), HKDF-SHA256, AES-256-GCM)."""
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    from cryptography.hazmat.primitives.serialization import (
        Encoding,
        PublicFormat,
        load_pem_private_key,
    )

    rec_priv = load_pem_private_key(recipient_pem, password=None)
    assert isinstance(rec_priv, ec.EllipticCurvePrivateKey)
    rec_pub = rec_priv.public_key()
    rec_pub_x963 = rec_pub.public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)

    eph_priv = ec.generate_private_key(ec.SECP256R1())
    enc = eph_priv.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
    dh = eph_priv.exchange(ec.ECDH(), rec_pub)

    kem_suite = b"KEM" + struct.pack(">H", 0x0010)
    hpke_suite = b"HPKE" + struct.pack(">HHH", 0x0010, 0x0001, 0x0002)

    eae_prk = sb._hpke_labeled_extract(kem_suite, b"", b"eae_prk", dh)
    shared_secret = sb._hpke_labeled_expand(
        kem_suite, eae_prk, b"shared_secret", enc + rec_pub_x963, 32
    )
    psk_id_hash = sb._hpke_labeled_extract(hpke_suite, b"", b"psk_id_hash", b"")
    info_hash = sb._hpke_labeled_extract(hpke_suite, b"", b"info_hash", b"")
    ks_context = b"\x00" + psk_id_hash + info_hash

    secret = sb._hpke_labeled_extract(hpke_suite, shared_secret, b"secret", b"")
    key = sb._hpke_labeled_expand(hpke_suite, secret, b"key", ks_context, 32)
    base_nonce = sb._hpke_labeled_expand(hpke_suite, secret, b"base_nonce", ks_context, 12)

    wrapped = AESGCM(key).encrypt(base_nonce, sym_key, b"")
    return enc, wrapped


def generate_p256_pem() -> bytes:
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.serialization import (
        Encoding,
        NoEncryption,
        PrivateFormat,
    )

    priv = ec.generate_private_key(ec.SECP256R1())
    return priv.private_bytes(Encoding.PEM, PrivateFormat.PKCS8, NoEncryption())


def create_real_aea1_file(
    tmp_path: Path,
    name: str,
    plaintext: bytes,
    *,
    fcs_pem: bytes,
    fcs_key_url: str,
) -> tuple[Path, bytes]:
    """Create a genuine Apple AEA1 archive using /usr/bin/aea encrypt with FCS HPKE auth-data."""
    plain_path = tmp_path / f"{name}.plain"
    aea_path = tmp_path / f"{name}.aea"
    plain_path.write_bytes(plaintext)

    sym_key = os.urandom(32)
    enc, wrapped = hpke_seal_aes_key(fcs_pem, sym_key)
    fcs_resp = json.dumps(
        {
            "enc-request": base64.b64encode(enc).decode("ascii"),
            "wrapped-key": base64.b64encode(wrapped).decode("ascii"),
        }
    ).encode("utf-8")

    url_file = tmp_path / f"{name}.url.txt"
    resp_file = tmp_path / f"{name}.resp.json"
    url_file.write_bytes(fcs_key_url.encode("utf-8"))
    resp_file.write_bytes(fcs_resp)

    sym_b64 = base64.b64encode(sym_key).decode("ascii")
    subprocess.run(
        [
            "/usr/bin/aea",
            "encrypt",
            "-profile",
            "1",
            "-i",
            str(plain_path),
            "-o",
            str(aea_path),
            "-key-value",
            f"base64:{sym_b64}",
            "-auth-data-key",
            "com.apple.wkms.fcs-key-url",
            "-auth-data",
            str(url_file),
            "-auth-data-key",
            "com.apple.wkms.fcs-response",
            "-auth-data",
            str(resp_file),
        ],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return aea_path, sym_key


class _LocalRangeServer:
    """In-process ThreadingHTTPServer supporting HEAD, Range (206), 302 redirects, and 503 fault injection."""

    def __init__(self, files: dict[str, bytes], *, fail_first_n_ranges: int = 0) -> None:
        self.files = files
        self.fail_remaining = fail_first_n_ranges
        self.lock = threading.Lock()
        self.requests: list[tuple[str, str, str | None]] = []

        parent = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt: str, *args: object) -> None:
                return

            def do_HEAD(self) -> None:
                parent.requests.append(("HEAD", self.path, None))
                if self.path == "/redirect.ipsw":
                    self.send_response(302)
                    self.send_header("Location", "/test.ipsw")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                data = parent.files.get(self.path)
                if data is None:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()

            def do_GET(self) -> None:
                rng = self.headers.get("Range")
                parent.requests.append(("GET", self.path, rng))
                if self.path == "/redirect.ipsw":
                    self.send_response(302)
                    self.send_header("Location", "/test.ipsw")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                data = parent.files.get(self.path)
                if data is None:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return

                if rng:
                    with parent.lock:
                        if parent.fail_remaining > 0:
                            parent.fail_remaining -= 1
                            self.send_response(503)
                            self.send_header("Content-Length", "0")
                            self.end_headers()
                            return
                    m = re.match(r"bytes=(\d+)-(\d+)$", rng)
                    if not m:
                        self.send_response(416)
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    start, end = int(m.group(1)), int(m.group(2))
                    end = min(end, len(data) - 1)
                    chunk = data[start : end + 1]
                    self.send_response(206)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
                    self.send_header("Content-Length", str(len(chunk)))
                    self.end_headers()
                    self.wfile.write(chunk)
                    return

                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    @property
    def base_url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def __enter__(self) -> _LocalRangeServer:
        self.thread.start()
        return self

    def __exit__(self, *args: object) -> None:
        self.server.shutdown()
        self.server.server_close()


def _zip_add_symlink(zf: zipfile.ZipFile, arcname: str, target: str) -> None:
    zi = zipfile.ZipInfo(arcname)
    zi.create_system = 3  # Unix
    zi.external_attr = (stat.S_IFLNK | 0o777) << 16
    zf.writestr(zi, target.encode("utf-8"))


def _zip_add_file(
    zf: zipfile.ZipFile,
    arcname: str,
    data: bytes,
    *,
    compress_type: int = zipfile.ZIP_DEFLATED,
    mode: int = 0o644,
) -> None:
    zi = zipfile.ZipInfo(arcname)
    zi.create_system = 3
    zi.external_attr = (stat.S_IFREG | mode) << 16
    zi.compress_type = compress_type
    zf.writestr(zi, data)


# ---------------------------------------------------------------------------
# 1. IPSW Catalog & Board Selection Tests
# ---------------------------------------------------------------------------


def test_ipsw_catalog_official_urls_and_selection():
    # M4 j715ap -> 26.6.2 (25G83)
    e_j715 = sb.select_ipsw_entry(device_class="j715ap")
    assert e_j715.version == "26.6.2"
    assert e_j715.build == "25G83"
    assert e_j715.url.startswith("https://updates.cdn-apple.com/2026SummerFCS/")
    assert "UniversalMac_26.6.2_25G83_Restore.ipsw" in e_j715.url

    # Other M4 / 26.6.2 boards
    for b in ("j575cap", "j575dap", "j604ap", "j614cap", "j614sap", "j616sap", "j623ap", "j624ap", "j713ap", "j773gap", "j773sap", "j615ap", "j700ap"):
        assert sb.select_ipsw_entry(device_class=b).version == "26.6.2"

    # M4 Max j616c, M5 family, M6 family -> 27.2.1 (26B131)
    for b in ("j616cap", "j704ap", "j714cap", "j714sap", "j716cap", "j716sap", "j804ap", "j813ap", "j815ap", "j873gap", "j873sap", "k114cap", "k116sap"):
        e = sb.select_ipsw_entry(device_class=b)
        assert e.version == "27.2.1"
        assert e.build == "26B131"
        assert "UniversalMac_27.2.1_26B131_Restore.ipsw" in e.url

    # M2 j413/j415 on macOS 27+ -> 27.2.1, on macOS 26 -> 26.6.2
    assert sb.select_ipsw_entry(device_class="j413ap", macos_version="27.2.1").version == "27.2.1"
    assert sb.select_ipsw_entry(device_class="j415ap", macos_version="26.6.2").version == "26.6.2"

    # Explicit build/version & URL overrides
    assert sb.select_ipsw_entry(device_class="j715ap", ipsw_version="27.2.1").build == "26B131"
    assert sb.select_ipsw_entry(device_class="j616cap", ipsw_version="25G83").version == "26.6.2"
    custom = sb.select_ipsw_entry(ipsw_url="https://example.invalid/custom.ipsw")
    assert custom.url == "https://example.invalid/custom.ipsw"

    with pytest.raises(ValueError):
        sb.select_ipsw_entry(ipsw_version="99.0.0")


# ---------------------------------------------------------------------------
# 2. Remote HTTP-Range ZIP Reader, Retries, Redirects, Cache & Symlinks Tests
# ---------------------------------------------------------------------------


def test_remote_zip_http_range_skips_os_dmg_retries_503_and_caches(tmp_path: Path):
    buf = io.BytesIO()
    huge_os_dmg = b"\xAA" * (4 * 1024 * 1024)  # 4 MiB fake root OS DMG (must NOT be downloaded!)
    stored_blob = os.urandom(600 * 1024)  # 600 KiB stored member (tests sequential stream path)
    with zipfile.ZipFile(buf, "w") as zf:
        _zip_add_file(zf, "094-OS.dmg.aea", huge_os_dmg, compress_type=zipfile.ZIP_STORED)
        _zip_add_file(zf, "BaseSystem.dmg", stored_blob, compress_type=zipfile.ZIP_STORED)
        _zip_add_file(zf, "SystemVersion.plist", plistlib.dumps({"ProductVersion": "26.6.2"}))
        _zip_add_file(
            zf,
            "BootabilityBundle/Restore/Bootability/Test.framework/Versions/A/Bin",
            b"BIN_DATA",
            mode=0o755,
        )
        _zip_add_symlink(
            zf,
            "BootabilityBundle/Restore/Bootability/Test.framework/Versions/Current",
            "A",
        )
    zip_bytes = buf.getvalue()
    assert len(zip_bytes) > 4_500_000

    cache_dir = tmp_path / "cache"
    with _LocalRangeServer({"/test.ipsw": zip_bytes}, fail_first_n_ranges=2) as srv:
        url = f"{srv.base_url}/redirect.ipsw"
        with sb.RemoteZipFile(
            url,
            cache_dir=cache_dir,
            chunk_size=65536,
            stream_chunk_size=262144,
            retries=5,
        ) as rzip:
            # Reading small plist must NOT download the 4 MiB OS DMG!
            sv = plistlib.loads(rzip.read("SystemVersion.plist"))
            assert sv["ProductVersion"] == "26.6.2"
            assert rzip.bytes_fetched < 300_000

            # Extract tree preserving symlink and executable permission
            out_tree = tmp_path / "tree"
            rzip.extract_tree("BootabilityBundle/Restore/Bootability", out_tree)
            link = out_tree / "Test.framework" / "Versions" / "Current"
            assert link.is_symlink()
            assert os.readlink(link) == "A"
            bin_path = out_tree / "Test.framework" / "Versions" / "A" / "Bin"
            assert bin_path.read_bytes() == b"BIN_DATA"
            assert bin_path.stat().st_mode & 0o111

            # Stream large stored member into cache
            out_bs = tmp_path / "bs1.dmg"
            rzip.extract_member("BaseSystem.dmg", out_bs)
            assert out_bs.read_bytes() == stored_blob
            assert rzip.bytes_fetched < 1_200_000  # 4 MiB OS DMG still never downloaded!

        # Second open with same cache_dir hits local cache (0 extra bytes for cached BaseSystem!)
        with sb.RemoteZipFile(url, cache_dir=cache_dir, chunk_size=65536) as rzip2:
            before_bytes = rzip2.bytes_fetched
            out_bs2 = tmp_path / "bs2.dmg"
            rzip2.extract_member("BaseSystem.dmg", out_bs2)
            assert out_bs2.read_bytes() == stored_blob
            assert rzip2.cache_hits >= 1
            assert rzip2.bytes_fetched == before_bytes


# ---------------------------------------------------------------------------
# 3. Apple AEA1 Header Parsing, RFC 9180 HPKE-v1 (Python & Swift) & Decryption
# ---------------------------------------------------------------------------


def test_hpke_v1_python_and_swift_backends_match_and_reject_tamper():
    pem = generate_p256_pem()
    expected_key = os.urandom(32)
    enc, wrapped = hpke_seal_aes_key(pem, expected_key)

    key_py = sb.derive_aea_fcs_key(pem, enc, wrapped, backend="cryptography")
    assert key_py == expected_key

    if sys.platform == "darwin" and os.path.isfile("/usr/bin/swift"):
        key_swift = sb.derive_aea_fcs_key(pem, enc, wrapped, backend="swift")
        assert key_swift == expected_key

    # Tampered ciphertext tag must fail cleanly
    tampered = bytearray(wrapped)
    tampered[-1] ^= 0xFF
    with pytest.raises(sb.AEADecryptionError):
        sb.derive_aea_fcs_key(pem, enc, bytes(tampered), backend="cryptography")


@pytest.mark.skipif(
    sys.platform != "darwin" or not os.path.isfile("/usr/bin/aea"),
    reason="Requires macOS /usr/bin/aea binary",
)
def test_real_aea1_decrypt_and_inplace_udif_verification(tmp_path: Path):
    pem = generate_p256_pem()
    udif_bytes = make_udif_dmg_bytes(16384)

    with _LocalRangeServer({"/fcs-keys/testkey": pem}) as srv:
        fcs_url = f"{srv.base_url}/fcs-keys/testkey"
        aea_file, expected_sym = create_real_aea1_file(
            tmp_path, "basesystem", udif_bytes, fcs_pem=pem, fcs_key_url=fcs_url
        )

        # Parse AEA1 header from stream
        with open(aea_file, "rb") as fp:
            hdr = sb.read_aea1_header_from_stream(fp)
        assert hdr.magic == b"AEA1"
        assert hdr.profile == 1
        assert hdr.fcs_key_url == fcs_url
        assert len(hdr.enc_request) == 65
        assert len(hdr.wrapped_key) == 48
        assert sb.derive_aea_fcs_key(pem, hdr.enc_request, hdr.wrapped_key) == expected_sym

        # Decrypt to separate output file with UDIF verification
        out_dmg = tmp_path / "arm64eBaseSystem.dmg"
        res = sb.decrypt_aea_file(
            aea_file,
            out_dmg,
            cache_dir=tmp_path / "fcs_cache",
            verify_udif=True,
            allow_http_local=True,
        )
        assert res["decrypted"] is True
        assert res["udif"]["magic"] == "koly"
        assert out_dmg.read_bytes() == udif_bytes
        assert not sb.is_aea1_file(out_dmg)

        # Decrypt IN-PLACE (src == dst, like ExclaveOS inside Preboot/<vgid>/restore/)
        inplace_copy = tmp_path / "exclave.dmg.aea"
        inplace_copy.write_bytes(aea_file.read_bytes())
        assert sb.is_aea1_file(inplace_copy)
        res_ip = sb.decrypt_aea_file(
            inplace_copy,
            inplace_copy,
            verify_udif=True,
            fcs_pem_override=pem,
        )
        assert res_ip["decrypted"] is True
        assert inplace_copy.read_bytes() == udif_bytes
        assert not sb.is_aea1_file(inplace_copy)

    # Passthrough for non-AEA1 file
    plain_src = tmp_path / "plain.dmg"
    plain_dst = tmp_path / "plain_copy.dmg"
    plain_src.write_bytes(udif_bytes)
    res_pt = sb.decrypt_aea_file(plain_src, plain_dst, verify_udif=True)
    assert res_pt["status"] == "passthrough"
    assert res_pt["decrypted"] is False
    assert plain_dst.read_bytes() == udif_bytes

    # Corrupt UDIF trailer rejected
    bad_dmg = tmp_path / "not_udif.dmg"
    bad_dmg.write_bytes(b"\x00" * 1024)
    with pytest.raises(sb.AEADecryptionError, match="koly"):
        sb.verify_udif_dmg(bad_dmg)


# ---------------------------------------------------------------------------
# 4. BuildManifest Identity Selection & bootcaches.plist Patching
# ---------------------------------------------------------------------------


def test_select_build_identity_and_bootcaches_patch():
    manifest = {
        "ProductVersion": "26.6.2",
        "ProductBuildVersion": "25G83",
        "BuildIdentities": [
            {
                "ApBoardID": "0x2E",
                "ApChipID": "0x8132",
                "Info": {
                    "DeviceClass": "j715ap",
                    "RestoreBehavior": "Erase",
                    "Variant": "Customer Erase Install (IPSW)",
                    "BuildNumber": "25G83",
                },
                "Manifest": {},
            },
            {
                "ApBoardID": "0x2E",
                "ApChipID": "0x8132",
                "Info": {
                    "DeviceClass": "j715ap",
                    "RestoreBehavior": "Erase",
                    "Variant": "macOS Customer",
                    "BuildNumber": "25G83",
                },
                "Manifest": {
                    "BaseSystem": {"Info": {"Path": "022-22048-093.dmg.aea"}},
                    "OS": {"Info": {"Path": "094-96884-092.dmg.aea"}},
                    "Ap,SystemVolumeCanonicalMetadata": {"Info": {"Path": "Firmware/os.mtree"}},
                    "Cryptex1,SystemOS": {"Info": {"Path": "094-97105-093.dmg.aea"}},
                    "RestoreRamDisk": {"Info": {"Path": "094-ramdisk.dmg"}},
                    "RestoreTrustCache": {"Info": {"Path": "Firmware/rd.tc"}},
                    "KernelCache": {"Info": {"Path": "kernelcache.release.mac16g"}},
                    "DeviceTree": {"Info": {"Path": "Firmware/all_flash/DeviceTree.j715ap.im4p"}},
                    "RestoreDeviceTree": {"Info": {"Path": "Firmware/all_flash/DeviceTree.j715ap.im4p"}},
                    "Ap,ExclaveOS": {"Info": {"Path": "094-96734-093.dmg.aea"}},
                },
            },
        ],
    }

    # Case-insensitive hex matching (0x2e vs 0x2E)
    ident, filtered = sb.select_build_identity(
        manifest, device_class="J715AP", chip_id="0x8132", board_id="0x2e"
    )
    assert ident["Info"]["Variant"] == "macOS Customer"
    assert len(filtered["BuildIdentities"]) == 1

    # Deduplicated restore manifest components skip OS/BaseSystem/Cryptex/mtree/RamDisk
    paths = sb.collect_restore_manifest_paths(ident)
    rel_paths = [p for _, p in paths]
    assert rel_paths == [
        "kernelcache.release.mac16g",
        "Firmware/all_flash/DeviceTree.j715ap.im4p",
        "094-96734-093.dmg.aea",
    ]

    with pytest.raises(sb.BuildIdentityNotFoundError):
        sb.select_build_identity(manifest, device_class="j715ap", chip_id=0x8132, board_id=0xFF)

    # macOS 26/27 bootcaches.plist without RestoreBundlePath
    bc_orig = {"bless2": {"Version": 1, "SupportsPairedRecovery": True}}
    patched, rpath, injected = sb.patch_bootcaches_plist(bc_orig)
    assert rpath == "restore"
    assert injected is True
    assert patched["bless2"]["RestoreBundlePath"] == "restore"
    assert "RestoreBundlePath" not in bc_orig  # non-mutating

    # Already-present RestoreBundlePath preserved
    bc_existing = {"bless2": {"Version": 1, "RestoreBundlePath": "custom_restore"}}
    patched2, rpath2, injected2 = sb.patch_bootcaches_plist(bc_existing)
    assert rpath2 == "custom_restore"
    assert injected2 is False
    assert patched2["bless2"]["RestoreBundlePath"] == "custom_restore"


# ---------------------------------------------------------------------------
# 5. Hard Safety Guard Tests
# ---------------------------------------------------------------------------


def test_hard_safety_guards_protect_macos_and_system_partitions():
    booted_vgid = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"

    # Protected volume labels refused
    for bad_label in ("Macintosh HD", "WIN11", "WINESP", "ASIWIN_TMP", "m1n1-dev", "Recovery", "", "a/b"):
        with pytest.raises(sb.SafetyViolationError):
            sb.validate_stub_label(bad_label)
    assert sb.validate_stub_label("Windows 11") == "Windows 11"

    # Protected mount paths refused
    for bad_mp in ("/", "/System", "/Volumes/Macintosh HD", "/Volumes/WINESP", "/Volumes/WIN11", "/Volumes/ASIWIN_TMP"):
        with pytest.raises(sb.SafetyViolationError):
            sb.assert_safe_mount_path(bad_mp)

    # Container matching booted macOS VGID refused
    with pytest.raises(sb.SafetyViolationError):
        sb.assert_safe_target_container(
            {"ContainerReference": "disk3", "CapacityCeiling": 100_000_000_000, "Volumes": []},
            booted_macos_vgid=booted_vgid,
            target_vgid=booted_vgid,
        )

    # Apple_APFS_ISC / Apple_APFS_Recovery / EFI / NTFS physical stores refused
    for bad_type in ("Apple_APFS_ISC", "Apple_APFS_Recovery", "EFI", "Microsoft Basic Data"):
        with pytest.raises(sb.SafetyViolationError):
            sb.assert_safe_target_container(
                {"ContainerReference": "disk1", "CapacityCeiling": 10_000_000_000, "Volumes": []},
                physical_store_info={"Content": bad_type},
                booted_macos_vgid=booted_vgid,
            )

    # Container containing Macintosh HD / WIN11 / WINESP / ASIWIN_TMP refused
    for bad_vol in ("Macintosh HD", "WINESP", "WIN11", "ASIWIN_TMP", "m1n1-dev"):
        with pytest.raises(sb.SafetyViolationError):
            sb.assert_safe_target_container(
                {
                    "ContainerReference": "disk4",
                    "CapacityCeiling": 10_000_000_000,
                    "Volumes": [{"Name": bad_vol, "Roles": ["System"], "MountPoint": ""}],
                },
                physical_store_info={"Content": "Apple_APFS"},
                booted_macos_vgid=booted_vgid,
            )

    # Undersized container (< 5.5 GB) refused
    with pytest.raises(sb.SafetyViolationError, match="too small"):
        sb.assert_safe_target_container(
            {"ContainerReference": "disk4", "CapacityCeiling": 2_500_000_000, "Volumes": []},
            physical_store_info={"Content": "Apple_APFS"},
            booted_macos_vgid=booted_vgid,
            min_size_bytes=sb.MIN_STUB_SIZE_BYTES,
        )

    # Safe 6.0 GB empty APFS stub container passes!
    sb.assert_safe_target_container(
        {
            "ContainerReference": "disk4",
            "CapacityCeiling": 6_000_000_000,
            "Volumes": [
                {"Name": "Windows 11", "Roles": ["System"], "MountPoint": "/Volumes/Windows 11"},
                {"Name": "Windows 11 - Data", "Roles": ["Data"], "MountPoint": ""},
                {"Name": "Preboot", "Roles": ["Preboot"], "MountPoint": ""},
                {"Name": "Recovery", "Roles": ["Recovery"], "MountPoint": ""},
            ],
        },
        physical_store_info={"Content": "Apple_APFS"},
        booted_macos_vgid=booted_vgid,
        target_vgid="11111111-2222-3333-4444-555555555555",
        min_size_bytes=sb.MIN_STUB_SIZE_BYTES,
    )


# ---------------------------------------------------------------------------
# 6. Full End-to-End build_stub() Pipeline Over Local HTTP-Range IPSW + Real AEA1
# ---------------------------------------------------------------------------


@pytest.mark.skipif(
    sys.platform != "darwin" or not os.path.isfile("/usr/bin/aea"),
    reason="Requires macOS /usr/bin/aea binary",
)
def test_full_end_to_end_build_stub_with_aea_exclave_and_recovery_app(tmp_path: Path):
    pem = generate_p256_pem()
    basesystem_udif = make_udif_dmg_bytes(16384)
    exclave_udif = make_udif_dmg_bytes(8192)
    huge_os_dmg = b"\x55" * (3 * 1024 * 1024)  # 3 MiB OS DMG (must be skipped!)

    with _LocalRangeServer({"/fcs-keys/mac26": pem}) as key_srv:
        fcs_url = f"{key_srv.base_url}/fcs-keys/mac26"
        bs_aea, _ = create_real_aea1_file(
            tmp_path, "bs", basesystem_udif, fcs_pem=pem, fcs_key_url=fcs_url
        )
        exclave_aea, _ = create_real_aea1_file(
            tmp_path, "exclave", exclave_udif, fcs_pem=pem, fcs_key_url=fcs_url
        )

        # Build synthetic UniversalMac_26.6.2 IPSW ZIP
        ipsw_buf = io.BytesIO()
        manifest = {
            "ProductVersion": "26.6.2",
            "ProductBuildVersion": "25G83",
            "BuildIdentities": [
                {
                    "ApBoardID": "0x2E",
                    "ApChipID": "0x8132",
                    "Info": {
                        "DeviceClass": "j715ap",
                        "RestoreBehavior": "Erase",
                        "Variant": "macOS Customer",
                        "BuildNumber": "25G83",
                    },
                    "Manifest": {
                        "BaseSystem": {"Info": {"Path": "022-22048-093.dmg.aea"}},
                        "OS": {"Info": {"Path": "094-96884-092.dmg.aea"}},
                        "Cryptex1,SystemOS": {"Info": {"Path": "094-97105-093.dmg.aea"}},
                        "Ap,ExclaveOS": {"Info": {"Path": "094-96734-093.dmg.aea"}},
                        "KernelCache": {"Info": {"Path": "kernelcache.release.mac16g"}},
                        "DeviceTree": {"Info": {"Path": "Firmware/all_flash/DeviceTree.j715ap.im4p"}},
                        "iBoot": {"Info": {"Path": "Firmware/all_flash/iBoot.j715.RELEASE.im4p"}},
                    },
                },
                {
                    "ApBoardID": "0x06",
                    "ApChipID": "0x6041",
                    "Info": {
                        "DeviceClass": "j616cap",
                        "RestoreBehavior": "Erase",
                        "Variant": "macOS Customer",
                        "BuildNumber": "25G83",
                    },
                    "Manifest": {},
                },
            ],
        }
        bootcaches_missing_restore = {
            "bless2": {"Version": 1, "SupportsPairedRecovery": True, "BootObjects": {}}
        }
        sysver = {
            "ProductBuildVersion": "25G83",
            "ProductName": "macOS",
            "ProductUserVisibleVersion": "26.6.2",
            "ProductVersion": "26.6.2",
        }
        restorever = {"RestoreVersion": "25.7.83.0.0"}

        with zipfile.ZipFile(ipsw_buf, "w") as zf:
            _zip_add_file(zf, "094-96884-092.dmg.aea", huge_os_dmg, compress_type=zipfile.ZIP_STORED)
            _zip_add_file(zf, "022-22048-093.dmg.aea", bs_aea.read_bytes(), compress_type=zipfile.ZIP_STORED)
            _zip_add_file(zf, "094-96734-093.dmg.aea", exclave_aea.read_bytes(), compress_type=zipfile.ZIP_STORED)
            _zip_add_file(zf, "BuildManifest.plist", plistlib.dumps(manifest))
            _zip_add_file(zf, "usr/standalone/bootcaches.plist", plistlib.dumps(bootcaches_missing_restore))
            _zip_add_file(zf, "SystemVersion.plist", plistlib.dumps(sysver))
            _zip_add_file(zf, "RestoreVersion.plist", plistlib.dumps(restorever))
            _zip_add_file(zf, "PlatformSupport.plist", plistlib.dumps({"SupportedBoardIds": ["J715AP"]}))
            _zip_add_file(zf, "kernelcache.release.mac16g", b"KC_IM4P_DATA")
            _zip_add_file(zf, "Firmware/all_flash/DeviceTree.j715ap.im4p", b"DT_J715")
            _zip_add_file(zf, "Firmware/all_flash/iBoot.j715.RELEASE.im4p", b"IBOOT_J715")
            _zip_add_file(
                zf,
                "Firmware/Manifests/restore/macOS Customer/apticket.j715ap.im4m",
                b"APTICKET_J715",
            )
            _zip_add_file(
                zf,
                "BootabilityBundle/Restore/Bootability/BootabilityBrain.framework/Versions/A/BootabilityBrain",
                b"BRAIN_BIN",
                mode=0o755,
            )
            _zip_add_symlink(
                zf,
                "BootabilityBundle/Restore/Bootability/BootabilityBrain.framework/Versions/Current",
                "A",
            )
            _zip_add_symlink(
                zf,
                "BootabilityBundle/Restore/Bootability/BootabilityBrain.framework/BootabilityBrain",
                "Versions/Current/BootabilityBrain",
            )
            _zip_add_file(
                zf,
                "BootabilityBundle/Restore/Firmware/Bootability.dmg.trustcache",
                b"TRUSTCACHE",
            )

        ipsw_bytes = ipsw_buf.getvalue()

        # Prepare mock AsiWin Recovery.app, stage1.macho, expanded Mach-O, boot.bin, AdminUserRecoveryInfo
        mock_app = tmp_path / "src_app" / "AsiWin Recovery.app"
        (mock_app / "Contents" / "MacOS").mkdir(parents=True)
        (mock_app / "Contents" / "Info.plist").write_bytes(
            plistlib.dumps({"CFBundleExecutable": "AsiWinRecovery"})
        )
        app_bin = mock_app / "Contents" / "MacOS" / "AsiWinRecovery"
        app_bin.write_bytes(b"#!/bin/sh\necho AsiWin\n")
        os.chmod(app_bin, 0o755)

        stage1_macho = tmp_path / "stage1.macho"
        stage1_macho.write_bytes(sb.MACHO_64_LE_MAGIC + b"\x00" * 4092)
        expanded_macho = tmp_path / "stage1-expanded.macho"
        expanded_macho.write_bytes(sb.MACHO_64_LE_MAGIC + b"\x11" * 8188)
        legacy_bin = tmp_path / "boot.bin"
        legacy_bin.write_bytes(b"RAW_BOOT_BIN" * 256)
        admin_plist = tmp_path / "AdminUserRecoveryInfo.plist"
        admin_plist.write_bytes(plistlib.dumps({"admin": {"GeneratedUID": "UID-1", "RealName": "Admin"}}))

        staging_root = tmp_path / "stub_out"
        cache_dir = tmp_path / "ipsw_cache"
        vgid = "12345678-1234-4321-8765-1234567890AB"

        with _LocalRangeServer({"/UniversalMac_26.6.2_25G83_Restore.ipsw": ipsw_bytes}) as ipsw_srv:
            res = sb.build_stub(
                staging_root=staging_root,
                label="Windows 11",
                board="j715ap",
                chip_id="0x8132",
                board_id="0x2E",
                ipsw_url=f"{ipsw_srv.base_url}/UniversalMac_26.6.2_25G83_Restore.ipsw",
                cache_dir=cache_dir,
                icon_src=sb.DEFAULT_ICON_PATH,
                recovery_app_src=mock_app,
                stage1_macho_src=stage1_macho,
                expanded_macho_src=expanded_macho,
                boot_bin_src=legacy_bin,
                admin_recovery_info_src=admin_plist,
                vgid=vgid,
                allow_http_local=True,
            )

    b = res["build"]
    assert b["restore_bundle_path"] == "restore"
    assert b["restore_bundle_path_injected"] is True
    assert "094-96734-093.dmg.aea" in b["decrypted_restore_images"]
    assert b["basesystem"]["decrypted"] is True
    assert b["basesystem"]["udif"]["magic"] == "koly"
    assert b["admin_recovery_info_copied"] is True
    assert b["icon_installed"] is True
    # Confirm 3 MiB OS DMG was NEVER downloaded!
    assert b["bytes_fetched"] < 1_000_000

    sys_dir = staging_root / "System"
    data_dir = staging_root / "Data"
    pb_vgid = staging_root / "Preboot" / vgid
    rec_vgid = staging_root / "Recovery" / vgid

    # System assertions
    sys_bc = plistlib.loads((sys_dir / "usr/standalone/bootcaches.plist").read_bytes())
    assert sys_bc["bless2"]["RestoreBundlePath"] == "restore"
    sys_sv = plistlib.loads((sys_dir / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
    assert sys_sv["ProductUserVisibleVersion"] == "26.6.2 (stub)"
    assert (sys_dir / "System/Library/CoreServices/PlatformSupport.plist").is_file()
    assert (sys_dir / ".VolumeIcon.icns").read_bytes()[:4] == b"icns"
    assert (sys_dir / "restore").is_symlink()
    assert Path(os.readlink(sys_dir / "restore")) == pb_vgid / "restore"

    # Data assertions
    assert (data_dir / "private/var/db/dslocal").is_dir()

    # Preboot assertions (single identity, symlinks, in-place decrypted ExclaveOS, AdminUserRecoveryInfo)
    pb_bm = plistlib.loads((pb_vgid / "restore/BuildManifest.plist").read_bytes())
    assert len(pb_bm["BuildIdentities"]) == 1
    assert pb_bm["BuildIdentities"][0]["Info"]["DeviceClass"] == "j715ap"
    assert (pb_vgid / "restore/apticket.j715ap.im4m").read_bytes() == b"APTICKET_J715"
    assert (pb_vgid / "restore/Bootability/Bootability.trustcache").read_bytes() == b"TRUSTCACHE"
    cur_link = pb_vgid / "restore/Bootability/BootabilityBrain.framework/Versions/Current"
    assert cur_link.is_symlink() and os.readlink(cur_link) == "A"
    # ExclaveOS decrypted in-place & UDIF verified!
    dec_exclave = pb_vgid / "restore/094-96734-093.dmg.aea"
    assert dec_exclave.read_bytes() == exclave_udif
    assert not sb.is_aea1_file(dec_exclave)
    assert (pb_vgid / "var/db/AdminUserRecoveryInfo.plist").is_file()

    # Recovery assertions
    dec_bs = rec_vgid / "usr/standalone/firmware/arm64eBaseSystem.dmg"
    assert dec_bs.read_bytes() == basesystem_udif
    assert sb.verify_udif_dmg(dec_bs)["magic"] == "koly"
    assert (rec_vgid / "SystemVersion.plist").is_file()
    assert (rec_vgid / "RestoreVersion.plist").is_file()
    assert (rec_vgid / "usr/standalone/bootcaches.plist").is_file()

    # AsiWin Recovery.app, install-config.json, Payloads, legacy step2.sh, IAPhysicalMedia-disabled.plist
    assert (sys_dir / "AsiWin Recovery.app/Contents/MacOS/AsiWinRecovery").is_file()
    cfg = json.loads((sys_dir / "AsiWinRecovery/install-config.json").read_text("utf-8"))
    assert cfg["schema"] == 1
    assert cfg["volumeName"] == "Windows 11"
    assert cfg["groupUUID"] == vgid
    assert len(cfg["systemUUID"]) == 36
    assert cfg["bootMode"] == "macho"
    assert cfg["deviceClass"] == "j715ap"
    assert cfg["macosIPSWVersion"] == "26.6.2"
    assert cfg["stage1RelPath"] == "AsiWinRecovery/Payloads/stage1.macho"
    assert len(cfg["stage1Sha256"]) == 64
    assert cfg["stage1ExpandedRelPath"] == "AsiWinRecovery/Payloads/stage1-expanded.macho"
    assert len(cfg["stage1ExpandedSha256"]) == 64
    assert cfg["payloads"]["stage1_macho"]["path"] == "AsiWinRecovery/Payloads/stage1.macho"
    assert cfg["payloads"]["expanded_macho"]["path"] == "AsiWinRecovery/Payloads/stage1-expanded.macho"
    assert cfg["payloads"]["legacy_boot_bin"]["path"] == "Finish Installation.app/Contents/Resources/boot.bin"
    assert (sys_dir / "AsiWinRecovery/Payloads/stage1.macho").read_bytes() == stage1_macho.read_bytes()
    assert (sys_dir / "AsiWinRecovery/Payloads/stage1-expanded.macho").read_bytes() == expanded_macho.read_bytes()

    step2 = sys_dir / "Finish Installation.app/Contents/Resources/step2.sh"
    assert step2.is_file()
    sh_chk = subprocess.run(["/bin/sh", "-n", str(step2)], check=False, stderr=subprocess.PIPE)
    assert sh_chk.returncode == 0, sh_chk.stderr.decode()

    iapm_dis = plistlib.loads((sys_dir / "IAPhysicalMedia-disabled.plist").read_bytes())
    assert iapm_dis["AppName"] == "AsiWin Recovery.app"
    assert not (sys_dir / ".IAPhysicalMedia").exists()


# ---------------------------------------------------------------------------
# 7. Bless Lifecycle & Atomic prepare_for_step2 Tests
# ---------------------------------------------------------------------------


def test_finalize_bless_verifies_vgid_and_atomically_arms_step2(tmp_path: Path):
    sys_dir = tmp_path / "StubSystem"
    cs = sys_dir / "System" / "Library" / "CoreServices"
    cs.mkdir(parents=True)
    # Start with disabled SystemVersion.plist to verify prepare_for_bless activates it first!
    (cs / "SystemVersion-disabled.plist").write_bytes(plistlib.dumps({"ProductVersion": "26.6.2"}))
    (sys_dir / "IAPhysicalMedia-disabled.plist").write_bytes(
        sb.render_iapm_plist(app_name="AsiWin Recovery.app")
    )

    stub_vgid = "99999999-8888-4777-6666-555555555555"
    macos_vgid = "AAAAAAAA-BBBB-4CCC-DDDD-EEEEEEEEEEEE"
    recorded_cmds: list[tuple[list[str], bytes | None]] = []

    def fake_run(cmd: list[str], **kwargs: object) -> subprocess.CompletedProcess[bytes]:
        recorded_cmds.append((list(cmd), kwargs.get("input")))  # type: ignore[arg-type]
        if cmd[:2] == ["/usr/sbin/bless", "--setBoot"]:
            # During bless --setBoot, SystemVersion.plist MUST be active!
            assert (cs / "SystemVersion.plist").is_file()
            assert not (sys_dir / ".IAPhysicalMedia").exists()
            return subprocess.CompletedProcess(cmd, 0, b"", b"")
        if cmd == ["/usr/sbin/bless", "--getBoot", "--plist"]:
            out = plistlib.dumps({"Boot Volume": "/dev/disk4s2"})
            return subprocess.CompletedProcess(cmd, 0, out, b"")
        if cmd == ["/usr/sbin/diskutil", "info", "-plist", "/dev/disk4s2"]:
            out = plistlib.dumps({"APFSVolumeGroupID": stub_vgid})
            return subprocess.CompletedProcess(cmd, 0, out, b"")
        raise AssertionError(f"Unexpected command: {cmd}")

    res = sb.finalize_bless(
        sys_dir,
        system_device="disk4s2",
        expected_vgid=stub_vgid,
        booted_macos_vgid=macos_vgid,
        user="admin",
        password="test-password",
        stdinpass=True,
        run_cmd=fake_run,
    )

    assert res["status"] == "blessed_and_armed"
    assert res["verification"]["confirmed"] is True
    assert res["verification"]["resolved_vgid"] == stub_vgid
    assert recorded_cmds[0][0] == [
        "/usr/sbin/bless",
        "--setBoot",
        "--device",
        "/dev/disk4s2",
        "--user",
        "admin",
        "--stdinpass",
    ]
    assert recorded_cmds[0][1] == b"test-password\n"

    # After verified bless, prepare_for_step2 atomically swapped both files!
    assert not (cs / "SystemVersion.plist").exists()
    assert (cs / "SystemVersion-disabled.plist").is_file()
    assert not (sys_dir / "IAPhysicalMedia-disabled.plist").exists()
    assert (sys_dir / ".IAPhysicalMedia").is_file()
    assert plistlib.loads((sys_dir / ".IAPhysicalMedia").read_bytes())["AppName"] == "AsiWin Recovery.app"


def test_finalize_bless_aborts_before_step2_on_vgid_mismatch_and_refuses_macos(tmp_path: Path):
    sys_dir = tmp_path / "StubSystem"
    cs = sys_dir / "System" / "Library" / "CoreServices"
    cs.mkdir(parents=True)
    (cs / "SystemVersion.plist").write_bytes(plistlib.dumps({"ProductVersion": "26.6.2"}))
    (sys_dir / "IAPhysicalMedia-disabled.plist").write_bytes(sb.render_iapm_plist())

    stub_vgid = "99999999-8888-4777-6666-555555555555"
    macos_vgid = "AAAAAAAA-BBBB-4CCC-DDDD-EEEEEEEEEEEE"

    # Refuses booted macOS VGID outright
    with pytest.raises(sb.SafetyViolationError):
        sb.finalize_bless(
            sys_dir,
            system_device="disk3s1",
            expected_vgid=macos_vgid,
            booted_macos_vgid=macos_vgid,
        )

    # On VGID mismatch from bless --getBoot --plist, MUST NOT run prepare_for_step2!
    def mismatch_run(cmd: list[str], **kwargs: object) -> subprocess.CompletedProcess[bytes]:
        if cmd[:2] == ["/usr/sbin/bless", "--setBoot"]:
            return subprocess.CompletedProcess(cmd, 0, b"", b"")
        if cmd == ["/usr/sbin/bless", "--getBoot", "--plist"]:
            return subprocess.CompletedProcess(cmd, 0, plistlib.dumps({"Boot Volume": "/dev/disk3s1"}), b"")
        if cmd == ["/usr/sbin/diskutil", "info", "-plist", "/dev/disk3s1"]:
            return subprocess.CompletedProcess(cmd, 0, plistlib.dumps({"APFSVolumeGroupID": macos_vgid}), b"")
        raise AssertionError(cmd)

    with pytest.raises(sb.BlessVerificationError, match="VGID mismatch"):
        sb.finalize_bless(
            sys_dir,
            system_device="disk4s2",
            expected_vgid=stub_vgid,
            booted_macos_vgid=macos_vgid,
            run_cmd=mismatch_run,
        )

    # Verify SystemVersion.plist stayed intact and .IAPhysicalMedia was NOT armed
    assert (cs / "SystemVersion.plist").is_file()
    assert (sys_dir / "IAPhysicalMedia-disabled.plist").is_file()
    assert not (sys_dir / ".IAPhysicalMedia").exists()


def test_stage_recovery_app_strips_appledouble_and_writes_localized_fallback_strings(tmp_path: Path):
    # 1. Scaffolded fallback mode writes Springboard-required en.lproj/InfoPlist.strings
    sys_fallback = tmp_path / "StubFallback"
    sys_fallback.mkdir()
    res_fb = sb.stage_asiwin_recovery_assets(
        sys_fallback,
        vgid="11111111-2222-4333-8444-555555555555",
        preboot_uuid="22222222-3333-4444-8555-666666666666",
        stub_label="Windows 11",
    )
    assert res_fb["recovery_app_mode"] == "scaffolded_fallback"
    fb_strings = (
        sys_fallback / "AsiWin Recovery.app/Contents/Resources/en.lproj/InfoPlist.strings"
    ).read_text("utf-8")
    assert '"CFBundleDisplayName" = "AsiWin Recovery";' in fb_strings
    fin_strings = (
        sys_fallback / "Finish Installation.app/Contents/Resources/en.lproj/InfoPlist.strings"
    ).read_text("utf-8")
    assert '"CFBundleDisplayName" = "Finish Windows 11 Boot Setup";' in fin_strings

    # 2. Copied mode skips AppleDouble ._* sidecars and restores executable permission bit
    src_app = tmp_path / "src" / "AsiWin Recovery.app"
    (src_app / "Contents/MacOS").mkdir(parents=True)
    (src_app / "Contents/Info.plist").write_bytes(
        plistlib.dumps({"CFBundleExecutable": "AsiWinRecovery", "CFBundleIconFile": "AppIcon.icns"})
    )
    exe = src_app / "Contents/MacOS/AsiWinRecovery"
    exe.write_bytes(b"#!/bin/sh\necho ok\n")
    os.chmod(exe, 0o644)  # Deliberately non-executable to test chmod restoration
    (src_app / "Contents/MacOS/._AsiWinRecovery").write_bytes(b"\x00\x05\x16\x07" + b"\x00" * 60)

    sys_copied = tmp_path / "StubCopied"
    sys_copied.mkdir()
    res_cp = sb.stage_asiwin_recovery_assets(
        sys_copied,
        vgid="11111111-2222-4333-8444-555555555555",
        preboot_uuid="22222222-3333-4444-8555-666666666666",
        stub_label="Windows 11",
        recovery_app_src=src_app,
    )
    assert res_cp["recovery_app_mode"] == "copied"
    dst_exe = sys_copied / "AsiWin Recovery.app/Contents/MacOS/AsiWinRecovery"
    assert dst_exe.is_file()
    assert dst_exe.stat().st_mode & 0o111
    assert not (sys_copied / "AsiWin Recovery.app/Contents/MacOS/._AsiWinRecovery").exists()
