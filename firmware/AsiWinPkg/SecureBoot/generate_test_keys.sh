#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# generate_test_keys.sh: Generate ephemeral local test PK, KEK, and db keys
# for AsiWinPkg UEFI Secure Boot verification (NEVER inside a git repository).
#
# Usage:
#   ./generate_test_keys.sh [--out /tmp/asiwin-sb-keys] [--days 365] [--cn-prefix "AsiWin Test"]
#
# Outputs (written strictly to OUT_DIR outside git):
#   - PK.{key,crt,der}, KEK.{key,crt,der}, db.{key,crt,der}, dbx.bin (placeholder SHA-256 ESL)
#   - owner.guid (fresh random RFC 4122 v4 owner GUID)
#   - If efitools (cert-to-efi-sig-list, sign-efi-sig-list) is installed:
#       PK.esl, KEK.esl, db.esl, PK.auth, KEK.auth, db.auth
#   - enroll_notes.txt (step-by-step UEFI Setup / EnrollFromDefaultKeysApp summary)
set -euo pipefail

OUT_DIR="/tmp/asiwin-sb-keys"
DAYS="365"
CN_PREFIX="AsiWin Test"

while [ $# -gt 0 ]; do
    case "$1" in
        --out)
            shift
            OUT_DIR="${1:-}"
            ;;
        --days)
            shift
            DAYS="${1:-}"
            ;;
        --cn-prefix)
            shift
            CN_PREFIX="${1:-}"
            ;;
        -h|--help)
            sed -n '3,16p' "$0"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument '$1'" >&2
            exit 2
            ;;
    esac
    shift
done

if [ -z "$OUT_DIR" ]; then
    echo "ERROR: --out directory must not be empty" >&2
    exit 2
fi

if ! command -v openssl >/dev/null 2>&1; then
    echo "ERROR: openssl is required to generate test Secure Boot certificates" >&2
    exit 1
fi

# Safety invariant: refuse to write private keys inside any git worktree
# (check nearest existing ancestor BEFORE creating directories).
PROBE_DIR="$OUT_DIR"
while [ ! -d "$PROBE_DIR" ]; do
    PARENT_DIR="$(dirname "$PROBE_DIR")"
    if [ "$PARENT_DIR" = "$PROBE_DIR" ]; then
        break
    fi
    PROBE_DIR="$PARENT_DIR"
done
PROBE_ABS="$(cd "$PROBE_DIR" && pwd -P)"
if git -C "$PROBE_ABS" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "ERROR: refusing to generate private keys inside a git repository ($OUT_DIR)." >&2
    echo "       Use an untracked path outside the repo, e.g. --out /tmp/asiwin-sb-keys" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
OUT_ABS="$(cd "$OUT_DIR" && pwd -P)"
if git -C "$OUT_ABS" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "ERROR: refusing to generate private keys inside a git repository ($OUT_ABS)." >&2
    echo "       Use an untracked path outside the repo, e.g. --out /tmp/asiwin-sb-keys" >&2
    exit 1
fi

umask 077

if command -v uuidgen >/dev/null 2>&1; then
    OWNER_GUID="$(uuidgen | tr '[:upper:]' '[:lower:]')"
else
    OWNER_GUID="$(python3 -c 'import uuid; print(uuid.uuid4())')"
fi
printf '%s\n' "$OWNER_GUID" > "$OUT_ABS/owner.guid"

gen_cert() {
    local role="$1"
    local cn="$2"
    openssl req -newkey rsa:2048 -nodes \
        -keyout "$OUT_ABS/${role}.key" \
        -new -x509 -sha256 -days "$DAYS" \
        -subj "/CN=${cn}/" \
        -out "$OUT_ABS/${role}.crt" >/dev/null 2>&1
    openssl x509 -in "$OUT_ABS/${role}.crt" -outform DER -out "$OUT_ABS/${role}.der"
    chmod 600 "$OUT_ABS/${role}.key"
}

echo "=== Generating ephemeral test Secure Boot keys in $OUT_ABS ==="
echo "Owner GUID: $OWNER_GUID"

gen_cert "PK"  "${CN_PREFIX} Platform Key (PK)"
gen_cert "KEK" "${CN_PREFIX} Key Exchange Key (KEK)"
gen_cert "db"  "${CN_PREFIX} Signature Database (db)"

# Generate a minimal valid SHA-256 EFI_SIGNATURE_LIST placeholder dbx.bin so
# `--default-keys-dir "$OUT_ABS"` (SecureBootDefaultKeysDxe + EnrollFromDefaultKeysApp)
# can provision dbxDefault out of the box (replace with Microsoft UEFI dbxupdate.bin for prod).
python3 - "$OWNER_GUID" "$OUT_ABS/dbx.bin" <<'PY'
import struct, sys, uuid
owner = uuid.UUID(sys.argv[1]).bytes_le
# EFI_CERT_SHA256_GUID = {c1c41626-504c-4092-aca9-41f936934328}
sha256_guid = uuid.UUID("c1c41626-504c-4092-aca9-41f936934328").bytes_le
sig_size = 16 + 32  # SignatureOwner (16B) + SHA-256 digest (32B)
list_size = 28 + sig_size
hdr = sha256_guid + struct.pack("<III", list_size, 0, sig_size)
# Placeholder dummy SHA-256 digest (all 0x00) for local test builds only
entry = owner + bytes(32)
with open(sys.argv[2], "wb") as f:
    f.write(hdr + entry)
PY

HAVE_EFITOOLS="no"
if command -v cert-to-efi-sig-list >/dev/null 2>&1 && \
   command -v sign-efi-sig-list >/dev/null 2>&1; then
    HAVE_EFITOOLS="yes"
    cert-to-efi-sig-list -g "$OWNER_GUID" "$OUT_ABS/PK.crt"  "$OUT_ABS/PK.esl"
    cert-to-efi-sig-list -g "$OWNER_GUID" "$OUT_ABS/KEK.crt" "$OUT_ABS/KEK.esl"
    cert-to-efi-sig-list -g "$OWNER_GUID" "$OUT_ABS/db.crt"  "$OUT_ABS/db.esl"

    # Self-sign PK, sign KEK with PK, sign db with KEK
    sign-efi-sig-list -g "$OWNER_GUID" -k "$OUT_ABS/PK.key"  -c "$OUT_ABS/PK.crt"  PK  "$OUT_ABS/PK.esl"  "$OUT_ABS/PK.auth"  >/dev/null
    sign-efi-sig-list -g "$OWNER_GUID" -k "$OUT_ABS/PK.key"  -c "$OUT_ABS/PK.crt"  KEK "$OUT_ABS/KEK.esl" "$OUT_ABS/KEK.auth" >/dev/null
    sign-efi-sig-list -g "$OWNER_GUID" -k "$OUT_ABS/KEK.key" -c "$OUT_ABS/KEK.crt" db  "$OUT_ABS/db.esl"  "$OUT_ABS/db.auth"  >/dev/null
fi

cat > "$OUT_ABS/enroll_notes.txt" <<EOF
AsiWinPkg Test Secure Boot Enrollment Notes
===========================================
Owner GUID : $OWNER_GUID
Output Dir : $OUT_ABS
efitools   : $HAVE_EFITOOLS

1. Copy ONLY public certificates (*.der, dbx.bin, and *.auth if generated) to a FAT32 ESP
   directory such as \EFI\ASIWIN\KEYS\ (NEVER copy *.key private keys to the ESP).

2. Option A — One-step build-time default key provisioning + EnrollFromDefaultKeysApp:
   - Build AsiWinPkg with:
       ./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot --default-keys-dir $OUT_ABS DEBUG
   - Boot to UEFI Shell and run EnrollFromDefaultKeysApp.efi (enrolls PKDefault/KEKDefault/dbDefault/dbxDefault).

3. Option B — Interactive enrollment via UEFI Setup (SecureBootConfigDxe):
   - Boot AsiWinPkg built with: ./firmware/build_uefi.sh --soc t8132 --hvc --secure-boot DEBUG
   - Enter Setup -> Device Manager -> Secure Boot Configuration
   - Set Secure Boot Mode = Custom Mode -> Custom Secure Boot Options
   - Enroll db  : DB Options  -> Enroll Signature -> Enroll Signature Using File -> \EFI\ASIWIN\KEYS\db.der
   - Enroll KEK : KEK Options -> Enroll KEK       -> Enroll KEK Using File       -> \EFI\ASIWIN\KEYS\KEK.der
   - Enroll PK  : PK Options  -> Enroll PK        -> Enroll PK Using File        -> \EFI\ASIWIN\KEYS\PK.der
     (Enrolling PK transitions SetupMode=0 and SecureBoot=1; EndOfDxe seals NVRAM via HVC 0xC6000040.)

4. To boot official Windows 11 ARM64 bootmgfw.efi with Secure Boot ON, also
   enroll Microsoft's public DER certificates into KEK and db (and replace dbx.bin
   with the official Microsoft UEFI dbxupdate_arm64.bin, supported up to 64 KiB):
   - KEK: Microsoft Corporation KEK CA 2011 / Microsoft Corporation KEK 2K CA 2023
   - db : Microsoft Windows Production PCA 2011 / Windows UEFI CA 2023
          Microsoft Corporation UEFI CA 2011 / Microsoft UEFI CA 2023

5. Remove $OUT_ABS when testing is complete so no stray test keys remain on disk.
EOF

echo "Generated certificates: PK.der, KEK.der, db.der, dbx.bin (efitools .esl/.auth: $HAVE_EFITOOLS)"
echo "Instructions saved to : $OUT_ABS/enroll_notes.txt"
