#!/usr/bin/env python3
"""Wave 12 Phase 3 pytest verification suite for hypervisor/pack_boot_bin.py.

Covers:
  - Canonical Wave 11-13 boot profiles (explicit_win_flags SSOT parity)
  - Pure-Python stdlib RFC 8032 Ed25519 fallback & cryptography parity + PEM/raw/hex loaders
  - Backward-compatible ASISIG00 (160B) extension header with MTPFW000 & BGRTBMP0
  - Fault injection: tampered signature, tampered win_flags, rogue-key re-sign, rollback gate
  - End-to-end CLI flags (--profile, --sign-ed25519, --verify-ed25519, --ab-slot,
    --slot-state, --rollback-epoch, --min-rollback-epoch, --build-profile)
"""

from __future__ import annotations

import base64
import binascii
import contextlib
import hashlib
import io
from pathlib import Path
import struct
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import pack_boot_bin as pbb  # noqa: E402


# Official RFC 8032 Section 7.1 Test Vectors (TEST 1, TEST 2, TEST 3)
RFC8032_VECTORS = (
    (
        bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60"),
        bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"),
        b"",
        bytes.fromhex(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"
        ),
    ),
    (
        bytes.fromhex("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb"),
        bytes.fromhex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c"),
        b"\x72",
        bytes.fromhex(
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
            "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"
        ),
    ),
    (
        bytes.fromhex("c5aa8df43f9f837bedb7442f31dcb7b166d38535076f094b85ce3a2e0b4458f7"),
        bytes.fromhex("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025"),
        b"\xaf\x82",
        bytes.fromhex(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
            "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"
        ),
    ),
)


def _expect_error(fn, substr: str) -> None:
    try:
        fn()
    except pbb.BootImageError as exc:
        if substr not in str(exc):
            raise AssertionError(f"Expected {substr!r} in error {str(exc)!r}") from exc
        return
    raise AssertionError(f"Expected BootImageError containing {substr!r}, but succeeded")


def _sample_blobs() -> tuple[bytes, bytes, bytes, bytes]:
    m1n1 = b"M1N1_WAVE12_BLOB_" * 1024 + b"\x11\x22\x33"
    uefi = b"UEFI_FD_WAVE12_" * 2048
    mtp = b"HIDF" + struct.pack("<IIII", 1, 20, 4096, 16) + (b"TPMT_J715_" * 410)[:4096]
    # Minimal valid 16x8 24-bit bottom-up BMP
    row_bytes = ((16 * 3) + 3) & ~3
    px_bytes = row_bytes * 8
    bmp = (
        struct.pack("<2sIHHI", b"BM", 54 + px_bytes, 0, 0, 54)
        + struct.pack("<IiiHHIIIIII", 40, 16, 8, 1, 24, 0, px_bytes, 2835, 2835, 0, 0)
        + bytes((i * 13 + 5) & 0xFF for i in range(px_bytes))
    )
    return m1n1, uefi, mtp, bmp


def _seed_to_pkcs8_pem(seed: bytes) -> bytes:
    der = pbb._PKCS8_ED25519_PREFIX + seed
    b64 = base64.encodebytes(der).decode("ascii")
    return f"-----BEGIN PRIVATE KEY-----\n{b64}-----END PRIVATE KEY-----\n".encode("ascii")


def _pub_to_spki_pem(pub: bytes) -> bytes:
    der = pbb._SPKI_ED25519_PREFIX + pub
    b64 = base64.encodebytes(der).decode("ascii")
    return f"-----BEGIN PUBLIC KEY-----\n{b64}-----END PUBLIC KEY-----\n".encode("ascii")


def test_canonical_wave11_to_wave13_boot_profiles() -> None:
    """Exact canonical explicit_win_flags parity with specs/platform_abi.json."""
    assert pbb.BOOT_PROFILES == {
        "wave11": 0x01CF13BF,
        "wave11-direct-icc": 0x03CF13BF,
        "wave12-gaming-wx": 0x0000000793CF13BF,
        "wave13-security-nv2": 0x00000007F3CF13BF,
    }
    assert pbb.HV_WIN_FLAG_THIN_EL2_WX == (1 << 28)
    assert pbb.HV_WIN_FLAG_NV2_NESTED == (1 << 29)
    assert pbb.HV_WIN_FLAG_NV2_VBS == (1 << 30)
    assert pbb.HV_WIN_FLAG_NVRAM_AUTH == (1 << 31)
    assert pbb.HV_WIN_FLAG_ANS_LBA_FIREWALL == (1 << 32)
    assert pbb.HV_WIN_FLAG_DMA_DART_LOCKDOWN == (1 << 33)
    assert pbb.HV_WIN_FLAG_BLACKBOX_RAMOOPS == (1 << 34)

    # Verify profile bit composition
    assert pbb.BOOT_PROFILES["wave12-gaming-wx"] == (
        pbb.BOOT_PROFILES["wave11-direct-icc"]
        | pbb.HV_WIN_FLAG_THIN_EL2_WX
        | pbb.HV_WIN_FLAG_NVRAM_AUTH
        | pbb.HV_WIN_FLAG_ANS_LBA_FIREWALL
        | pbb.HV_WIN_FLAG_DMA_DART_LOCKDOWN
        | pbb.HV_WIN_FLAG_BLACKBOX_RAMOOPS
    )
    assert pbb.BOOT_PROFILES["wave13-security-nv2"] == (
        pbb.BOOT_PROFILES["wave12-gaming-wx"]
        | pbb.HV_WIN_FLAG_NV2_NESTED
        | pbb.HV_WIN_FLAG_NV2_VBS
    )

    m1n1, uefi, _, _ = _sample_blobs()
    for pname, expected_wf in pbb.BOOT_PROFILES.items():
        img, man = pbb.pack_boot_image(m1n1, uefi, "t8132", profile=pname)
        assert man.explicit_win_flags == expected_wf
        assert not man.has_asisig
        assert (man.flags >> 16) == 0
        v_man, v_m1, v_u = pbb.verify_and_unpack(img)
        assert v_man == man and v_m1 == m1n1 and v_u == uefi

    # Conflicting --profile and --win-flags MUST fail
    _expect_error(
        lambda: pbb.pack_boot_image(
            m1n1, uefi, "t8132", profile="wave12-gaming-wx", win_flags=0x01CF13BF
        ),
        "conflicting",
    )


def test_rfc8032_ed25519_pure_and_default_parity() -> None:
    """Both pure-Python stdlib RFC 8032 fallback and active backend match official vectors."""
    for seed, exp_pub, msg, exp_sig in RFC8032_VECTORS:
        assert pbb._ed25519_pure_public_from_seed(seed) == exp_pub
        assert pbb.ed25519_public_from_seed(seed) == exp_pub
        assert pbb._ed25519_pure_sign(seed, msg) == exp_sig
        assert pbb.ed25519_sign(seed, msg) == exp_sig
        assert pbb._ed25519_pure_verify(exp_pub, msg, exp_sig)
        assert pbb.ed25519_verify(exp_pub, msg, exp_sig)

        # Flip 1 bit -> reject
        bad_sig = bytearray(exp_sig)
        bad_sig[0] ^= 0x01
        assert not pbb._ed25519_pure_verify(exp_pub, msg, bytes(bad_sig))
        assert not pbb.ed25519_verify(exp_pub, msg, bytes(bad_sig))

        # Malleable signature S + L >= L -> reject
        s_val = int.from_bytes(exp_sig[32:], "little") + pbb._ED25519_L
        mal_sig = exp_sig[:32] + s_val.to_bytes(32, "little")
        assert not pbb._ed25519_pure_verify(exp_pub, msg, mal_sig)
        assert not pbb.ed25519_verify(exp_pub, msg, mal_sig)

    # Key loaders accept raw 32B, 64-char hex, and PKCS#8 / SPKI PEM
    seed0, pub0, _, _ = RFC8032_VECTORS[0]
    assert pbb.load_ed25519_private_seed(seed0) == seed0
    assert pbb.load_ed25519_private_seed(seed0.hex().encode("ascii") + b"\n") == seed0
    assert pbb.load_ed25519_private_seed(_seed_to_pkcs8_pem(seed0)) == seed0
    assert pbb.load_ed25519_public_key(pub0) == pub0
    assert pbb.load_ed25519_public_key(pub0.hex().encode("ascii") + b"\n") == pub0
    assert pbb.load_ed25519_public_key(_pub_to_spki_pem(pub0)) == pub0


def test_asisig00_roundtrip_layout_and_fault_injection() -> None:
    """ASISIG00 (160B) layout with MTPFW000 + BGRTBMP0, signature checks, and attack rejection."""
    m1n1, uefi, mtp, bmp = _sample_blobs()
    seed0, pub0, _, _ = RFC8032_VECTORS[0]
    seed1, pub1, _, _ = RFC8032_VECTORS[1]

    img, man = pbb.pack_boot_image(
        m1n1,
        uefi,
        "t8132",
        profile="wave12-gaming-wx",
        mtp_fw=mtp,
        bgrt_bmp=bmp,
        ed25519_privkey=seed0,
        ab_slot="b",
        slot_state="trial",
        rollback_epoch=12,
        build_profile="prod",
    )

    # Flag bit discipline: bits 3 & 4 ONLY, ZERO bits touched in [31:16]
    assert (man.flags & pbb.FLAG_ED25519_SIG) == pbb.FLAG_ED25519_SIG
    assert (man.flags & pbb.FLAG_AB_SLOT_META) == pbb.FLAG_AB_SLOT_META
    assert (man.flags >> 16) == 0

    # Exact header ordering inside the 16 KiB manifest page:
    # +0: ASIBOOT0 (160B), +160: MTPFW000 (72B), +232: BGRTBMP0 (72B), +304: ASISIG00 (160B)
    moff = man.manifest_offset
    assert img[moff : moff + 8] == pbb.IMAGE_MAGIC
    assert img[moff + 160 : moff + 168] == pbb.MTP_EXT_MAGIC
    assert img[moff + 232 : moff + 240] == pbb.BGRT_EXT_MAGIC
    assert img[moff + 304 : moff + 312] == pbb.ASISIG_EXT_MAGIC
    assert all(b == 0 for b in img[moff + 464 : moff + pbb.IMAGE_ALIGNMENT])

    assert man.has_asisig
    assert man.sig_alg == pbb.ASISIG_ALG_ED25519
    assert man.ab_slot == 1
    assert man.slot_state == 2
    assert man.build_profile == 2
    assert man.rollback_epoch == 12
    assert man.signer_pubkey == pub0

    # Full verification with pinned pubkey + min_rollback_epoch succeeds
    vm, vm1, vu, vmtp, vbmp = pbb.verify_and_unpack_full(
        img, verify_ed25519_pubkey=pub0, min_rollback_epoch=12
    )
    assert vm == man and vm1 == m1n1 and vu == uefi and vmtp == mtp and vbmp == bmp

    # 1. Anti-rollback rejection (epoch 12 < min 13)
    _expect_error(
        lambda: pbb.verify_and_unpack_full(img, verify_ed25519_pubkey=pub0, min_rollback_epoch=13),
        "rollback_epoch",
    )

    # 2. Wrong pinned pubkey rejection
    _expect_error(
        lambda: pbb.verify_and_unpack_full(img, verify_ed25519_pubkey=pub1),
        "signer public key",
    )

    # 3. Corrupted signature bit -> rejected (even without pinned pubkey)
    bad_sig = bytearray(img)
    bad_sig[moff + 304 + 96] ^= 0x01
    # Recompute ASISIG00 ext_crc32 so CRC passes and Ed25519 verification is what catches it!
    sig_slice = bytearray(bad_sig[moff + 304 : moff + 464])
    sig_slice[20:24] = b"\0\0\0\0"
    struct.pack_into("<I", bad_sig, moff + 304 + 20, binascii.crc32(sig_slice) & 0xFFFFFFFF)
    _expect_error(lambda: pbb.verify_and_unpack_full(bytes(bad_sig)), "Ed25519 signature")

    # 4. Attacker tampers explicit_win_flags & recomputes CRCs + manifest digest (without private key)
    tampered_wf = bytearray(img)
    struct.pack_into("<Q", tampered_wf, moff + 152, 0x01CF13BF)
    hdr_zero = bytearray(tampered_wf[moff : moff + 160])
    hdr_zero[pbb._HEADER_CRC32_OFFSET : pbb._HEADER_CRC32_OFFSET + 4] = b"\0\0\0\0"
    struct.pack_into(
        "<I", tampered_wf, moff + pbb._HEADER_CRC32_OFFSET, binascii.crc32(hdr_zero) & 0xFFFFFFFF
    )
    new_digest = hashlib.sha256(
        bytes(tampered_wf[moff : moff + 304])
        + bytes(tampered_wf[moff + 304 : moff + 324])
        + bytes(tampered_wf[moff + 328 : moff + 368])
    ).digest()
    tampered_wf[moff + 304 + 64 : moff + 304 + 96] = new_digest
    sig_slice2 = bytearray(tampered_wf[moff + 304 : moff + 464])
    sig_slice2[20:24] = b"\0\0\0\0"
    struct.pack_into("<I", tampered_wf, moff + 304 + 20, binascii.crc32(sig_slice2) & 0xFFFFFFFF)
    _expect_error(lambda: pbb.verify_and_unpack_full(bytes(tampered_wf)), "Ed25519 signature")

    # 5. Rogue-key re-signing attack: attacker re-signs with seed1 -> rejected when pub0 is pinned
    rogue_img, _ = pbb.pack_boot_image(
        m1n1,
        uefi,
        "t8132",
        profile="wave12-gaming-wx",
        ed25519_privkey=seed1,
        ab_slot="b",
        slot_state="trial",
        rollback_epoch=12,
        build_profile="prod",
    )
    _expect_error(
        lambda: pbb.verify_and_unpack_full(rogue_img, verify_ed25519_pubkey=pub0),
        "signer public key",
    )

    # 6. Non-zero padding right after ASISIG00 -> rejected
    bad_pad = bytearray(img)
    bad_pad[moff + 464] = 0x99
    _expect_error(lambda: pbb.verify_and_unpack_full(bytes(bad_pad)), "non-zero padding")

    # 7. Unsigned metadata-only ASISIG00 works without --verify-ed25519, fails WITH --verify-ed25519
    unsigned_img, unsigned_man = pbb.pack_boot_image(
        m1n1,
        uefi,
        "t8132",
        profile="wave13-security-nv2",
        ab_slot="a",
        slot_state="confirmed",
        rollback_epoch=3,
        build_profile="dev",
    )
    assert unsigned_man.has_asisig and unsigned_man.sig_alg == pbb.ASISIG_ALG_NONE
    assert (unsigned_man.flags & pbb.FLAG_AB_SLOT_META) != 0
    assert (unsigned_man.flags & pbb.FLAG_ED25519_SIG) == 0
    vm_u, _, _, _, _ = pbb.verify_and_unpack_full(unsigned_img, min_rollback_epoch=3)
    assert vm_u == unsigned_man
    _expect_error(
        lambda: pbb.verify_and_unpack_full(unsigned_img, verify_ed25519_pubkey=pub0),
        "not Ed25519-signed",
    )


def test_cli_wave12_sign_verify_profiles_and_ab_metadata() -> None:
    """End-to-end CLI tests for --profile, --sign-ed25519, --verify-ed25519, A/B & rollback."""
    m1n1, uefi, _, _ = _sample_blobs()
    seed0, pub0, _, _ = RFC8032_VECTORS[0]
    _, pub1, _, _ = RFC8032_VECTORS[1]

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        p_m1n1 = tmp / "m1n1.bin"
        p_uefi = tmp / "uefi.fd"
        p_sk_pem = tmp / "release.priv.pem"
        p_pk_pem = tmp / "release.pub.pem"
        p_pk_raw = tmp / "release.pub.bin"
        p_pk_wrong = tmp / "other.pub.bin"
        p_out = tmp / "asiwin-t8132-wave12-slotb.bin"

        p_m1n1.write_bytes(m1n1)
        p_uefi.write_bytes(uefi)
        p_sk_pem.write_bytes(_seed_to_pkcs8_pem(seed0))
        p_pk_pem.write_bytes(_pub_to_spki_pem(pub0))
        p_pk_raw.write_bytes(pub0)
        p_pk_wrong.write_bytes(pub1)

        # Pack with --profile wave12-gaming-wx, PEM private key, Slot B trial prod epoch 7
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = pbb.main(
                [
                    "--m1n1",
                    str(p_m1n1),
                    "--uefi",
                    str(p_uefi),
                    "--soc",
                    "t8132",
                    "--profile",
                    "wave12-gaming-wx",
                    "--sign-ed25519",
                    str(p_sk_pem),
                    "--ab-slot",
                    "b",
                    "--slot-state",
                    "trial",
                    "--rollback-epoch",
                    "7",
                    "--build-profile",
                    "prod",
                    "--output",
                    str(p_out),
                    "--verify",
                    "--verify-ed25519",
                    str(p_pk_pem),
                ]
            )
        assert rc == 0
        out_txt = buf.getvalue()
        assert "0x0000000793cf13bf" in out_txt
        assert "slot=B (trial)" in out_txt
        assert "profile=prod" in out_txt
        assert "rollback_epoch=7" in out_txt
        assert "sig=Ed25519" in out_txt

        # Standalone --inspect with raw pubkey & --min-rollback-epoch 7 succeeds
        ibuf = io.StringIO()
        with contextlib.redirect_stdout(ibuf):
            rc_ok = pbb.main(
                [
                    "--inspect",
                    str(p_out),
                    "--verify-ed25519",
                    str(p_pk_raw),
                    "--min-rollback-epoch",
                    "7",
                ]
            )
        assert rc_ok == 0

        # Standalone --inspect with wrong pubkey MUST exit 1
        ebuf = io.StringIO()
        with contextlib.redirect_stderr(ebuf):
            rc_bad_key = pbb.main(
                ["--inspect", str(p_out), "--verify-ed25519", str(p_pk_wrong)]
            )
        assert rc_bad_key == 1
        assert "signer public key" in ebuf.getvalue()

        # Standalone --inspect with higher --min-rollback-epoch 8 MUST exit 1
        ebuf2 = io.StringIO()
        with contextlib.redirect_stderr(ebuf2):
            rc_bad_epoch = pbb.main(
                [
                    "--inspect",
                    str(p_out),
                    "--verify-ed25519",
                    str(p_pk_pem),
                    "--min-rollback-epoch",
                    "8",
                ]
            )
        assert rc_bad_epoch == 1
        assert "rollback_epoch" in ebuf2.getvalue()


if __name__ == "__main__":
    test_canonical_wave11_to_wave13_boot_profiles()
    test_rfc8032_ed25519_pure_and_default_parity()
    test_asisig00_roundtrip_layout_and_fault_injection()
    test_cli_wave12_sign_verify_profiles_and_ab_metadata()
    print("[PASS] test_pack_boot_bin_wave12 (4/4 suites passed)")
