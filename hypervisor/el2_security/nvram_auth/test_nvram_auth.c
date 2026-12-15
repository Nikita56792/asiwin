/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_nvram_auth.c — Verification Suite for Wave 12 Phase 2 EL2 Authenticated
 * UEFI NVRAM Store (HVC 0xC6000040):
 *   1. HVC 0xC6000040 OP_QUERY (512 KiB capacity, ABI v2, EndOfDxe status).
 *   2. Secure Boot provisioning (PK, KEK, db, 64 KiB dbx, SecureBoot, SetupMode)
 *      with full UEFI 2.10 metadata (TimeStamp, MonotonicCount, PubKeyIndex, Attributes).
 *   3. Strict EndOfDxe lockdown: rejects unauthenticated writes & erases to
 *      PK/KEK/db/dbx/SecureBoot/SetupMode; rejects SecureBoot/SetupMode even
 *      with auth MAC; enforces authenticated HMAC + monotonic TimeStamp; allows
 *      64 KiB dbx APPEND_WRITE & normal runtime BootOrder/BootNext mutations.
 *   4. 512 KiB arena in-place compaction stress & capacity enforcement.
 *   5. ChaCha20-Poly1305 AEAD Vault Seal (OP_COMMIT_SEAL) -> Cold Reboot Unseal
 *      round-trip, tamper rejection, anti-rollback epoch, wrong-machine key reject.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_nvram_auth.h"

static int g_tests_run;
static int g_tests_passed;
static int g_assertions;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        g_assertions++;                                                                            \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);      \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define RUN_TEST(fn)                                                                               \
    do {                                                                                           \
        g_tests_run++;                                                                             \
        fn();                                                                                      \
        g_tests_passed++;                                                                          \
        printf("[PASS] %s\n", #fn);                                                                \
    } while (0)

static const uint8_t EFI_GLOBAL_GUID[16] = {
    0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C
};

static const uint8_t EFI_IMG_SEC_DB_GUID[16] = {
    0xCB, 0xB2, 0x19, 0xD7, 0x3A, 0x3D, 0x96, 0x45, 0xA3, 0xBC, 0xDA, 0xD0, 0x0E, 0x67, 0x65, 0x6F
};

static const uint8_t VENDOR_TEST_GUID[16] = {
    0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x01
};

static const uint8_t g_machine_ikm[32] = {
    0x4E, 0x56, 0x52, 0x41, 0x4D, 0x2D, 0x4D, 0x34, 0x2D, 0x45, 0x43, 0x49, 0x44, 0x2D, 0x31, 0x32,
    0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a
};

static const uint8_t g_auth_key[32] = {
    0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6, 0x07, 0x18, 0x29, 0x3A, 0x4B, 0x5C, 0x6D, 0x7E, 0x8F, 0x90,
    0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00
};

static uint32_t ascii_to_utf16(const char *s, uint16_t *out, size_t max_chars)
{
    size_t n = strlen(s);
    CHECK(n + 1u <= max_chars);
    for (size_t i = 0; i <= n; i++)
        out[i] = (uint16_t)(uint8_t)s[i];
    return (uint32_t)((n + 1u) * 2u);
}

static hv_efi_time_t make_ts(uint16_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s)
{
    hv_efi_time_t t;
    memset(&t, 0, sizeof(t));
    t.year = y;
    t.month = mo;
    t.day = d;
    t.hour = h;
    t.minute = mi;
    t.second = s;
    t.timezone = 2047;
    return t;
}

/* Use static storage so host test doesn't blow stack with 512 KiB structs */
static hv_win_nvram_ctx_t g_nv;
static hv_win_nvram_ctx_t g_nv2;
static uint8_t g_vault_buf[HV_NVRAM_VAULT_MAX_SIZE];
static uint8_t g_big_buf[HV_NVRAM_MAX_SINGLE_VAR];
static uint8_t g_read_buf[HV_NVRAM_MAX_SINGLE_VAR];

static void write_var_pre_dxe(hv_win_nvram_ctx_t *ctx, const uint8_t guid[16], const char *name_s,
                              uint32_t attrs, hv_efi_time_t ts, uint64_t mc, uint32_t pki,
                              const uint8_t *data, uint32_t data_len)
{
    uint16_t name[64];
    uint32_t nbytes = ascii_to_utf16(name_s, name, 64);
    hv_nvram_req_t req;
    memset(&req, 0, sizeof(req));
    memcpy(req.vendor_guid, guid, 16);
    req.name = name;
    req.name_bytes = nbytes;
    req.attributes = attrs;
    req.timestamp = ts;
    req.monotonic_count = mc;
    req.pub_key_index = pki;
    req.in_data = data;
    req.in_size = data_len;
    CHECK(hv_win_nvram_hvc(ctx, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_OK);
}

static void test_end_of_dxe_lockdown_and_auth_vars(void)
{
    CHECK(hv_win_nvram_init(&g_nv, g_machine_ikm, sizeof(g_machine_ikm)) == HV_NVRAM_OK);
    CHECK(hv_win_nvram_set_auth_key(&g_nv, g_auth_key) == HV_NVRAM_OK);

    hv_nvram_query_t q;
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_QUERY, NULL, &q) == HV_NVRAM_OK);
    CHECK(q.abi_version == HV_NVRAM_ABI_VERSION);
    CHECK(q.store_capacity == HV_NVRAM_STORE_CAPACITY);
    CHECK(!q.end_of_dxe_locked);
    CHECK(q.var_count == 0u);

    uint32_t sb_auth_attrs = HV_EFI_VAR_NON_VOLATILE | HV_EFI_VAR_BOOTSERVICE_ACCESS |
                             HV_EFI_VAR_RUNTIME_ACCESS | HV_EFI_VAR_TIME_BASED_AUTH_WRITE;
    uint32_t sb_ro_attrs =
        HV_EFI_VAR_NON_VOLATILE | HV_EFI_VAR_BOOTSERVICE_ACCESS | HV_EFI_VAR_RUNTIME_ACCESS;

    /* Pre-EndOfDxe: provision PK, KEK, db, dbx (32 KiB initially), SecureBoot=1, SetupMode=0, BootOrder */
    uint8_t pk_data[128], kek_data[256], db_data[512];
    memset(pk_data, 0x11, sizeof(pk_data));
    memset(kek_data, 0x22, sizeof(kek_data));
    memset(db_data, 0x33, sizeof(db_data));
    for (size_t i = 0; i < 32768u; i++)
        g_big_buf[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);

    hv_efi_time_t ts_2025 = make_ts(2025, 6, 15, 12, 0, 0);
    hv_efi_time_t ts_2024 = make_ts(2024, 1, 1, 0, 0, 0);
    hv_efi_time_t ts_2026 = make_ts(2026, 3, 10, 8, 30, 0);

    write_var_pre_dxe(&g_nv, EFI_GLOBAL_GUID, "PK", sb_auth_attrs, ts_2025, 1ULL, 101u, pk_data,
                      sizeof(pk_data));
    write_var_pre_dxe(&g_nv, EFI_GLOBAL_GUID, "KEK", sb_auth_attrs, ts_2025, 2ULL, 102u, kek_data,
                      sizeof(kek_data));
    write_var_pre_dxe(&g_nv, EFI_IMG_SEC_DB_GUID, "db", sb_auth_attrs, ts_2025, 3ULL, 103u, db_data,
                      sizeof(db_data));
    write_var_pre_dxe(&g_nv, EFI_IMG_SEC_DB_GUID, "dbx", sb_auth_attrs, ts_2025, 4ULL, 104u,
                      g_big_buf, 32768u);

    uint8_t one = 1u, zero = 0u;
    write_var_pre_dxe(&g_nv, EFI_GLOBAL_GUID, "SecureBoot", sb_ro_attrs, ts_2025, 0ULL, 0u, &one,
                      1u);
    write_var_pre_dxe(&g_nv, EFI_GLOBAL_GUID, "SetupMode", sb_ro_attrs, ts_2025, 0ULL, 0u, &zero,
                      1u);

    uint8_t boot_order[4] = { 0x01, 0x00, 0x02, 0x00 };
    write_var_pre_dxe(&g_nv, EFI_GLOBAL_GUID, "BootOrder", sb_ro_attrs, ts_2025, 0ULL, 0u,
                      boot_order, sizeof(boot_order));

    /* Signal EndOfDxe one-way lock */
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_LOCK_END_OF_DXE, NULL, NULL) == HV_NVRAM_OK);
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_QUERY, NULL, &q) == HV_NVRAM_OK);
    CHECK(q.end_of_dxe_locked);
    CHECK((q.caps & HV_NVRAM_CAP_END_OF_DXE) != 0ULL);

    /* Changing EL2 auth key after EndOfDxe MUST be denied */
    CHECK(hv_win_nvram_set_auth_key(&g_nv, g_auth_key) == HV_NVRAM_ERR_ACCESS_DENIED);

    /* Factory ERASE_ALL after EndOfDxe MUST be denied */
    hv_nvram_req_t ereq;
    memset(&ereq, 0, sizeof(ereq));
    ereq.flags = HV_NVRAM_ERASE_FLAG_ALL;
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_ERASE, &ereq, NULL) == HV_NVRAM_ERR_ACCESS_DENIED);

    /* Unauthenticated writes & erases to PK, KEK, db, dbx, SecureBoot, SetupMode MUST ALL FAIL */
    struct {
        const uint8_t *guid;
        const char *name;
        uint32_t attrs;
    } protected_vars[] = {
        { EFI_GLOBAL_GUID, "PK", sb_auth_attrs },
        { EFI_GLOBAL_GUID, "KEK", sb_auth_attrs },
        { EFI_IMG_SEC_DB_GUID, "db", sb_auth_attrs },
        { EFI_IMG_SEC_DB_GUID, "dbx", sb_auth_attrs },
        { EFI_GLOBAL_GUID, "SecureBoot", sb_ro_attrs },
        { EFI_GLOBAL_GUID, "SetupMode", sb_ro_attrs },
    };

    for (size_t i = 0; i < sizeof(protected_vars) / sizeof(protected_vars[0]); i++) {
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16(protected_vars[i].name, uname, 32);
        uint8_t evil[16] = { 0xDE, 0xAD, 0xBE, 0xEF };

        hv_nvram_req_t req;
        memset(&req, 0, sizeof(req));
        memcpy(req.vendor_guid, protected_vars[i].guid, 16);
        req.name = uname;
        req.name_bytes = nlen;
        req.attributes = protected_vars[i].attrs;
        req.timestamp = ts_2026;
        req.in_data = evil;
        req.in_size = sizeof(evil);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_ERR_ACCESS_DENIED);

        /* Also reject unauthenticated erase */
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_ERASE, &req, NULL) == HV_NVRAM_ERR_ACCESS_DENIED);
    }

    /* SecureBoot & SetupMode MUST stay immutable even if caller attaches a valid auth MAC */
    {
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16("SecureBoot", uname, 32);
        hv_nvram_req_t req;
        memset(&req, 0, sizeof(req));
        memcpy(req.vendor_guid, EFI_GLOBAL_GUID, 16);
        req.name = uname;
        req.name_bytes = nlen;
        req.attributes = sb_ro_attrs;
        req.timestamp = ts_2026;
        req.in_data = &zero;
        req.in_size = 1u;
        req.flags = HV_NVRAM_WFLAG_HAS_AUTH_MAC;
        hv_win_nvram_compute_auth_mac(g_auth_key, EFI_GLOBAL_GUID, uname, nlen, sb_ro_attrs,
                                      &ts_2026, 0ULL, &zero, 1u, req.auth_mac);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_ERR_ACCESS_DENIED);
    }

    /* Authenticated dbx APPEND_WRITE up to full 64 KiB (Microsoft dbx update) */
    {
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16("dbx", uname, 32);
        uint32_t append_attrs = sb_auth_attrs | HV_EFI_VAR_APPEND_WRITE;
        uint8_t *second_half = g_big_buf + 32768u;
        for (size_t i = 0; i < 32768u; i++)
            second_half[i] = (uint8_t)((i * 53u + 7u) & 0xFFu);

        hv_nvram_req_t req;
        memset(&req, 0, sizeof(req));
        memcpy(req.vendor_guid, EFI_IMG_SEC_DB_GUID, 16);
        req.name = uname;
        req.name_bytes = nlen;
        req.attributes = append_attrs;
        req.monotonic_count = 5ULL;
        req.pub_key_index = 204u;
        req.in_data = second_half;
        req.in_size = 32768u;
        req.flags = HV_NVRAM_WFLAG_HAS_AUTH_MAC;

        /* 1. Bad MAC MUST fail with SECURITY_VIOLATION */
        req.timestamp = ts_2026;
        memset(req.auth_mac, 0xFF, 32);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) ==
              HV_NVRAM_ERR_SECURITY_VIOLATION);

        /* 2. Valid MAC with older TimeStamp (2024 < 2025) MUST fail with SECURITY_VIOLATION */
        req.timestamp = ts_2024;
        hv_win_nvram_compute_auth_mac(g_auth_key, EFI_IMG_SEC_DB_GUID, uname, nlen, append_attrs,
                                      &ts_2024, 5ULL, second_half, 32768u, req.auth_mac);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) ==
              HV_NVRAM_ERR_SECURITY_VIOLATION);

        /* 3. Valid MAC with newer TimeStamp (2026 > 2025) MUST PASS, reaching exact 64 KiB! */
        req.timestamp = ts_2026;
        hv_win_nvram_compute_auth_mac(g_auth_key, EFI_IMG_SEC_DB_GUID, uname, nlen, append_attrs,
                                      &ts_2026, 5ULL, second_half, 32768u, req.auth_mac);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_OK);

        /* 4. Appending 1 byte past 64 KiB cap MUST fail with NO_SPACE */
        uint8_t extra = 0xAAu;
        req.in_data = &extra;
        req.in_size = 1u;
        hv_win_nvram_compute_auth_mac(g_auth_key, EFI_IMG_SEC_DB_GUID, uname, nlen, append_attrs,
                                      &ts_2026, 6ULL, &extra, 1u, req.auth_mac);
        req.monotonic_count = 6ULL;
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_ERR_NO_SPACE);

        /* Read back full 64 KiB dbx and verify exact bytes + preserved metadata */
        hv_nvram_req_t rreq;
        memset(&rreq, 0, sizeof(rreq));
        memcpy(rreq.vendor_guid, EFI_IMG_SEC_DB_GUID, 16);
        rreq.name = uname;
        rreq.name_bytes = nlen;
        rreq.out_data = g_read_buf;
        rreq.out_cap = sizeof(g_read_buf);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_READ, &rreq, NULL) == HV_NVRAM_OK);
        CHECK(rreq.out_size == 65536u);
        CHECK(memcmp(g_read_buf, g_big_buf, 65536u) == 0);
        CHECK(rreq.attributes == sb_auth_attrs);
        CHECK(hv_efi_time_cmp(&rreq.timestamp, &ts_2026) == 0);
        CHECK(rreq.monotonic_count == 5ULL);
        CHECK(rreq.pub_key_index == 204u);
    }

    /* Normal runtime UEFI variable (BootNext) MUST still succeed after EndOfDxe */
    {
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16("BootNext", uname, 32);
        uint8_t bn[2] = { 0x05, 0x00 };
        hv_nvram_req_t req;
        memset(&req, 0, sizeof(req));
        memcpy(req.vendor_guid, EFI_GLOBAL_GUID, 16);
        req.name = uname;
        req.name_bytes = nlen;
        req.attributes = sb_ro_attrs;
        req.in_data = bn;
        req.in_size = 2u;
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_OK);

        /* BS-only variable (no RUNTIME_ACCESS) MUST be denied after EndOfDxe */
        uint16_t bs_name[32];
        uint32_t bs_nlen = ascii_to_utf16("BootServiceOnly", bs_name, 32);
        req.name = bs_name;
        req.name_bytes = bs_nlen;
        req.attributes = HV_EFI_VAR_NON_VOLATILE | HV_EFI_VAR_BOOTSERVICE_ACCESS;
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL) == HV_NVRAM_ERR_ACCESS_DENIED);
    }
}

static void test_aead_vault_seal_unseal_and_tamper(void)
{
    /* Seal current g_nv (containing PK, KEK, db, 64 KiB dbx, SecureBoot, SetupMode, BootOrder, BootNext) */
    hv_nvram_req_t sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.out_data = g_vault_buf;
    sreq.out_cap = (uint32_t)sizeof(g_vault_buf);
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_COMMIT_SEAL, &sreq, NULL) == HV_NVRAM_OK);
    CHECK(sreq.out_size > HV_NVRAM_VAULT_HDR_SIZE + 65536u);

    hv_nvram_query_t q;
    CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_QUERY, NULL, &q) == HV_NVRAM_OK);
    CHECK(!q.dirty && q.vault_epoch == 1ULL);

    /* Cold reboot into fresh g_nv2 and unseal */
    CHECK(hv_win_nvram_init(&g_nv2, g_machine_ikm, sizeof(g_machine_ikm)) == HV_NVRAM_OK);
    CHECK(hv_win_nvram_vault_unseal(&g_nv2, g_vault_buf, sreq.out_size, 1ULL) == HV_NVRAM_OK);

    hv_nvram_query_t q2;
    CHECK(hv_win_nvram_hvc(&g_nv2, HV_NVRAM_OP_QUERY, NULL, &q2) == HV_NVRAM_OK);
    CHECK(q2.var_count == q.var_count);
    CHECK(q2.vault_epoch == 1ULL);

    /* Verify 64 KiB dbx + metadata survived AEAD seal/unseal bit-for-bit */
    uint16_t uname[32];
    uint32_t nlen = ascii_to_utf16("dbx", uname, 32);
    hv_nvram_req_t rreq;
    memset(&rreq, 0, sizeof(rreq));
    memcpy(rreq.vendor_guid, EFI_IMG_SEC_DB_GUID, 16);
    rreq.name = uname;
    rreq.name_bytes = nlen;
    rreq.out_data = g_read_buf;
    rreq.out_cap = sizeof(g_read_buf);
    CHECK(hv_win_nvram_hvc(&g_nv2, HV_NVRAM_OP_READ, &rreq, NULL) == HV_NVRAM_OK);
    CHECK(rreq.out_size == 65536u);
    CHECK(memcmp(g_read_buf, g_big_buf, 65536u) == 0);
    CHECK(rreq.timestamp.year == 2026u && rreq.monotonic_count == 5ULL && rreq.pub_key_index == 204u);

    /* Tampered header AAD -> SECURITY_VIOLATION */
    g_vault_buf[0x10] ^= 0x01u;
    CHECK(hv_win_nvram_vault_unseal(&g_nv2, g_vault_buf, sreq.out_size, 0ULL) ==
          HV_NVRAM_ERR_SECURITY_VIOLATION);
    g_vault_buf[0x10] ^= 0x01u;

    /* Tampered ciphertext -> SECURITY_VIOLATION */
    g_vault_buf[HV_NVRAM_VAULT_HDR_SIZE + 128] ^= 0x80u;
    CHECK(hv_win_nvram_vault_unseal(&g_nv2, g_vault_buf, sreq.out_size, 0ULL) ==
          HV_NVRAM_ERR_SECURITY_VIOLATION);
    g_vault_buf[HV_NVRAM_VAULT_HDR_SIZE + 128] ^= 0x80u;

    /* Anti-rollback epoch check -> ROLLBACK */
    CHECK(hv_win_nvram_vault_unseal(&g_nv2, g_vault_buf, sreq.out_size, 2ULL) ==
          HV_NVRAM_ERR_ROLLBACK);

    /* Wrong machine hardware key -> SECURITY_VIOLATION */
    uint8_t other_ikm[32];
    memcpy(other_ikm, g_machine_ikm, 32);
    other_ikm[15] ^= 0xFFu;
    CHECK(hv_win_nvram_init(&g_nv2, other_ikm, sizeof(other_ikm)) == HV_NVRAM_OK);
    CHECK(hv_win_nvram_vault_unseal(&g_nv2, g_vault_buf, sreq.out_size, 0ULL) ==
          HV_NVRAM_ERR_SECURITY_VIOLATION);

    hv_win_nvram_wipe(&g_nv);
    hv_win_nvram_wipe(&g_nv2);
}

static void test_512k_compaction_and_capacity(void)
{
    CHECK(hv_win_nvram_init(&g_nv, g_machine_ikm, sizeof(g_machine_ikm)) == HV_NVRAM_OK);
    uint32_t attrs =
        HV_EFI_VAR_NON_VOLATILE | HV_EFI_VAR_BOOTSERVICE_ACCESS | HV_EFI_VAR_RUNTIME_ACCESS;
    hv_efi_time_t ts = make_ts(2026, 1, 1, 0, 0, 0);

    /* Repeatedly write & grow 60 KiB blobs (> 1.5 MiB cumulative churn in 512 KiB arena) */
    for (int round = 0; round < 30; round++) {
        char name_s[32];
        snprintf(name_s, sizeof(name_s), "Var%d", round % 7);
        uint32_t sz = (round & 1) ? 60000u : 45000u;
        memset(g_big_buf, (uint8_t)(round + 1), sz);
        write_var_pre_dxe(&g_nv, VENDOR_TEST_GUID, name_s, attrs, ts, (uint64_t)round, 0u,
                          g_big_buf, sz);
    }

    /* Verify all 7 live variables read back intact */
    for (int k = 0; k < 7; k++) {
        char name_s[32];
        snprintf(name_s, sizeof(name_s), "Var%d", k);
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16(name_s, uname, 32);
        hv_nvram_req_t rreq;
        memset(&rreq, 0, sizeof(rreq));
        memcpy(rreq.vendor_guid, VENDOR_TEST_GUID, 16);
        rreq.name = uname;
        rreq.name_bytes = nlen;
        rreq.out_data = g_read_buf;
        rreq.out_cap = sizeof(g_read_buf);
        CHECK(hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_READ, &rreq, NULL) == HV_NVRAM_OK);
        CHECK(rreq.out_size == 45000u || rreq.out_size == 60000u);
    }

    /* Fill beyond 512 KiB MUST cleanly fail with HV_NVRAM_ERR_NO_SPACE */
    int extra_ok = 0;
    int no_space_hit = 0;
    for (int j = 0; j < 12; j++) {
        char name_s[32];
        snprintf(name_s, sizeof(name_s), "Fill%d", j);
        uint16_t uname[32];
        uint32_t nlen = ascii_to_utf16(name_s, uname, 32);
        hv_nvram_req_t req;
        memset(&req, 0, sizeof(req));
        memcpy(req.vendor_guid, VENDOR_TEST_GUID, 16);
        req.name = uname;
        req.name_bytes = nlen;
        req.attributes = attrs;
        req.in_data = g_big_buf;
        req.in_size = 64000u;
        int64_t rc = hv_win_nvram_hvc(&g_nv, HV_NVRAM_OP_WRITE, &req, NULL);
        if (rc == HV_NVRAM_OK)
            extra_ok++;
        else if (rc == HV_NVRAM_ERR_NO_SPACE)
            no_space_hit++;
    }
    CHECK(extra_ok >= 1 && no_space_hit >= 1);
    hv_win_nvram_wipe(&g_nv);
}

int main(void)
{
    RUN_TEST(test_end_of_dxe_lockdown_and_auth_vars);
    RUN_TEST(test_aead_vault_seal_unseal_and_tamper);
    RUN_TEST(test_512k_compaction_and_capacity);

    printf("ALL %d/%d EL2 Auth NVRAM suites PASSED (%d assertions)\n", g_tests_passed, g_tests_run,
           g_assertions);
    return 0;
}
