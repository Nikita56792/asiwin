/* SPDX-License-Identifier: GPL-2.0-or-later OR MIT */
/*
 * test_blackbox_ab.c — Verification Suite for Wave 12 Phase 3:
 *   1. Official RFC 8032 Section 7.1 Ed25519 Test Vectors (TEST 1, 2, 3) +
 *      malleability (S >= L), non-canonical y >= p, and tamper rejection.
 *   2. ASISIG00 (160B) Ed25519 Manifest Verifier & Anti-Rollback Gate.
 *   3. 4 MiB RAMOOPS Crash-Only Blackbox (HVC 0xC6000041): warm-reboot survival,
 *      256-event trace wrap, 64 KiB log wrap + automatic secret redaction,
 *      outbound-only OP_QUERY/OP_READ_AND_WIPE, zero inbound control path.
 *   4. 3-Strike WDT A/B Slot Rollback State Machine (HVC 0xC6000042):
 *      broken Slot B -> 3 WDT strikes -> automatic Slot B -> Slot A fallback,
 *      plus healthy Slot B promotion, WDT disarm & min_rollback_epoch ratchet.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hv_win_blackbox_ab.h"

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

static void hex_to_bytes(const char *hex, uint8_t *out, size_t out_len)
{
    for (size_t i = 0; i < out_len; i++) {
        unsigned int v = 0;
        CHECK(sscanf(hex + i * 2u, "%2x", &v) == 1);
        out[i] = (uint8_t)v;
    }
}

/* Static 4 MiB simulated warm-reboot-persistent DRAM region */
static uint8_t g_ramoops_4m[HV_BLACKBOX_REGION_SIZE];
static uint8_t g_dump_buf[sizeof(hv_blackbox_record_t) + 1024u];

/* ============================================================================
 * Suite 1: Official RFC 8032 Section 7.1 Ed25519 Test Vectors + Hardening
 * ============================================================================ */

static void test_rfc8032_ed25519_vectors(void)
{
    /* RFC 8032 Section 7.1 TEST 1 (empty message) */
    uint8_t pk1[32], sig1[64];
    hex_to_bytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk1, 32);
    hex_to_bytes("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                 "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
                 sig1, 64);
    CHECK(hv_ed25519_verify(pk1, (const uint8_t *)"", 0, sig1));

    /* RFC 8032 Section 7.1 TEST 2 (1-byte 0x72) */
    uint8_t pk2[32], sig2[64], msg2[1] = { 0x72 };
    hex_to_bytes("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", pk2, 32);
    hex_to_bytes("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                 "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
                 sig2, 64);
    CHECK(hv_ed25519_verify(pk2, msg2, sizeof(msg2), sig2));

    /* RFC 8032 Section 7.1 TEST 3 (2-byte 0xaf82) */
    uint8_t pk3[32], sig3[64], msg3[2] = { 0xaf, 0x82 };
    hex_to_bytes("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", pk3, 32);
    hex_to_bytes("6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
                 "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
                 sig3, 64);
    CHECK(hv_ed25519_verify(pk3, msg3, sizeof(msg3), sig3));

    /* Negative tests: bit-flip in signature, message, wrong pubkey, malleable S >= L */
    uint8_t bad_sig[64];
    memcpy(bad_sig, sig3, 64);
    bad_sig[0] ^= 0x01u;
    CHECK(!hv_ed25519_verify(pk3, msg3, sizeof(msg3), bad_sig));

    memcpy(bad_sig, sig3, 64);
    bad_sig[63] ^= 0x01u;
    CHECK(!hv_ed25519_verify(pk3, msg3, sizeof(msg3), bad_sig));

    uint8_t bad_msg3[2] = { 0xaf, 0x83 };
    CHECK(!hv_ed25519_verify(pk3, bad_msg3, sizeof(bad_msg3), sig3));
    CHECK(!hv_ed25519_verify(pk1, msg3, sizeof(msg3), sig3));

    /* Malleability attack: add L to S -> S >= L MUST be rejected */
    static const uint8_t L_bytes[32] = {
        0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde,
        0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x10
    };
    memcpy(bad_sig, sig1, 64);
    uint16_t carry = 0;
    for (int i = 0; i < 32; i++) {
        uint16_t sum = (uint16_t)bad_sig[32 + i] + (uint16_t)L_bytes[i] + carry;
        bad_sig[32 + i] = (uint8_t)sum;
        carry = sum >> 8;
    }
    CHECK(!hv_ed25519_verify(pk1, (const uint8_t *)"", 0, bad_sig));

    /* Non-canonical pubkey y >= 2^255 - 19 MUST be rejected */
    uint8_t bad_pk[32];
    memset(bad_pk, 0xFF, 32);
    bad_pk[31] = 0x7Fu;
    CHECK(!hv_ed25519_verify(bad_pk, (const uint8_t *)"", 0, sig1));
}

/* ============================================================================
 * Suite 2: ASISIG00 (160B) Ed25519 Manifest & Anti-Rollback Verification
 * ============================================================================ */

static void test_asisig00_manifest_verification(void)
{
    uint8_t manifest[160], asisig[160], pk[32];
    for (size_t i = 0; i < 160u; i++)
        manifest[i] = (uint8_t)((i * 7u + 3u) & 0xFFu);

    hex_to_bytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", pk, 32);
    hex_to_bytes("41534953494730300100a00001000102020300005c4670520500000000000000"
                 "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"
                 "772decff3e6d6a99946f2b9fa42c8c263856f0e28391106f839dbea4574c3ab6"
                 "a15d6a68d01bed20953bda5a2cd797783246d96cb81ab1ba565fbbd1ea4e5e0f"
                 "be3d910cd0c3c6175048f6f9cfd0483b3260a675074c21b1e8324924fdd7420b",
                 asisig, 160);

    hv_asisig_t parsed;
    CHECK(hv_win_asisig_verify(manifest, NULL, NULL, asisig, pk, 5ULL, &parsed) == HV_BB_OK);
    CHECK(parsed.ab_slot == HV_AB_SLOT_B);
    CHECK(parsed.slot_state == HV_AB_STATE_TRIAL);
    CHECK(parsed.build_profile == HV_AB_BUILD_PROD);
    CHECK(parsed.boot_strikes_max == 3u);
    CHECK(parsed.rollback_epoch == 5ULL);

    /* Anti-rollback gate: min_rollback_epoch = 6 > 5 MUST FAIL */
    CHECK(hv_win_asisig_verify(manifest, NULL, NULL, asisig, pk, 6ULL, NULL) == HV_BB_ERR_ROLLBACK);

    /* Tampered manifest byte (e.g. win_flags / m1n1 sha256) MUST FAIL */
    manifest[152] ^= 0x01u;
    CHECK(hv_win_asisig_verify(manifest, NULL, NULL, asisig, pk, 0ULL, NULL) == HV_BB_ERR_BAD_SIG);
    manifest[152] ^= 0x01u;

    /* Untrusted pubkey MUST FAIL */
    uint8_t wrong_pk[32];
    hex_to_bytes("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", wrong_pk, 32);
    CHECK(hv_win_asisig_verify(manifest, NULL, NULL, asisig, wrong_pk, 0ULL, NULL) ==
          HV_BB_ERR_BAD_SIG);

    /* Corrupt ASISIG00 CRC32 MUST FAIL */
    asisig[0x18] ^= 0x01u;
    CHECK(hv_win_asisig_verify(manifest, NULL, NULL, asisig, pk, 0ULL, NULL) == HV_BB_ERR_CORRUPT);
}

/* ============================================================================
 * Suite 3: 4 MiB RAMOOPS Crash-Only Blackbox (HVC 0xC6000041)
 * ============================================================================ */

static void test_ramoops_blackbox_warm_reboot_and_redaction(void)
{
    memset(g_ramoops_4m, 0, sizeof(g_ramoops_4m));

    hv_win_blackbox_ctx_t bb;
    CHECK(hv_win_blackbox_attach(&bb, g_ramoops_4m, sizeof(g_ramoops_4m), 42ULL) == HV_BB_OK);
    CHECK(!bb.has_prior_crash);

    /* Record 300 trace events (verifies 256-entry wrap keeping events 44..299 in order) */
    for (uint32_t i = 0; i < 300u; i++) {
        hv_win_blackbox_trace(&bb, 1000ULL + (uint64_t)i * 10ULL, (uint16_t)(i % 10u), 0x10u, 0u,
                              (uint64_t)i, 0xBEEF0000ULL + i);
    }

    /* Fill > 64 KiB log ring including secret leaks that MUST be redacted */
    const char *filler = "EL2: Stage-2 page table walk ok, cpu=0, vmid=1\n";
    size_t flen = strlen(filler);
    for (int i = 0; i < 1500; i++)
        hv_win_blackbox_log(&bb, filler, flen);

    const char *secret_line =
        "DEBUG: EPS=0123456789abcdef VMK=deadbeefcafebabe PIN=847291 "
        "PASSWORD=MySecretPass AEAD_KEY=9988776655443322 status=ok\n";
    hv_win_blackbox_log(&bb, secret_line, strlen(secret_line));

    /* Capture EL2 panic before simulated warm reboot */
    uint64_t pcs[10];
    for (uint32_t c = 0; c < 10u; c++)
        pcs[c] = 0xFFFF800000100000ULL + (uint64_t)c * 0x100ULL;
    CHECK(hv_win_blackbox_capture_panic(&bb, HV_PANIC_WX_VIOLATION, 999999ULL, 3u,
                                        0xFFFF800000100340ULL, 0x92000047ULL, 0x0000000140008000ULL,
                                        0x600003C9ULL, 0x80000001ULL, 0x0001000080000000ULL, pcs,
                                        10u) == HV_BB_OK);

    /* Simulated WARM REBOOT: attach fresh context to SAME untouched 4 MiB RAMOOPS DRAM */
    hv_win_blackbox_ctx_t bb_next;
    CHECK(hv_win_blackbox_attach(&bb_next, g_ramoops_4m, sizeof(g_ramoops_4m), 43ULL) == HV_BB_OK);
    CHECK(bb_next.has_prior_crash);

    /* 1. Outbound OP_QUERY(0) sees intact crash dump */
    hv_blackbox_query_t q;
    CHECK(hv_win_blackbox_hvc(&bb_next, HV_BLACKBOX_OP_QUERY, NULL, 0, NULL, &q) == HV_BB_OK);
    CHECK(q.has_crash && q.crc_valid);
    CHECK(q.panic_reason == HV_PANIC_WX_VIOLATION);
    CHECK(q.crashing_cpu == 3u);
    CHECK(q.boot_id == 42ULL);
    CHECK(q.elr_el2 == 0xFFFF800000100340ULL);
    CHECK(q.esr_el2 == 0x92000047ULL);
    CHECK(q.far_el2 == 0x0000000140008000ULL);
    CHECK(q.trace_count == HV_BLACKBOX_TRACE_CAP);
    CHECK(q.log_len == HV_BLACKBOX_LOG_CAP);
    CHECK(q.redactions_count == 5u);

    /* 2. ZERO inbound control path: ANY opcode >= 2 MUST be rejected! */
    for (uint64_t bad_op = 2ULL; bad_op < 10ULL; bad_op++) {
        CHECK(hv_win_blackbox_hvc(&bb_next, bad_op, g_dump_buf, sizeof(g_dump_buf), NULL, NULL) ==
              HV_BB_ERR_UNSUPPORTED);
    }

    /* 3. Outbound OP_READ_AND_WIPE(1) extracts full dump & wipes 4 MiB region */
    size_t dlen = 0;
    CHECK(hv_win_blackbox_hvc(&bb_next, HV_BLACKBOX_OP_READ_AND_WIPE, g_dump_buf,
                              sizeof(g_dump_buf), &dlen, NULL) == HV_BB_OK);
    CHECK(dlen == q.dump_size);

    /* Verify header + chronological traces (44..299) + sanitized 64 KiB log */
    const hv_blackbox_hdr_t *dhdr = (const hv_blackbox_hdr_t *)g_dump_buf;
    CHECK(memcmp(dhdr->magic, "ASIBB01\0", 8) == 0);
    CHECK(dhdr->cpu_pc[3] == 0xFFFF800000100300ULL);

    const hv_blackbox_trace_evt_t *traces =
        (const hv_blackbox_trace_evt_t *)(g_dump_buf + sizeof(hv_blackbox_hdr_t));
    CHECK(traces[0].arg0 == 44ULL);
    CHECK(traces[255].arg0 == 299ULL);

    const uint8_t *log_out = g_dump_buf + sizeof(hv_blackbox_hdr_t) +
                             HV_BLACKBOX_TRACE_CAP * sizeof(hv_blackbox_trace_evt_t);
    CHECK(!hv_win_blackbox_contains_secret_marker(log_out, HV_BLACKBOX_LOG_CAP));
    /* Ensure raw secrets are completely absent from outbound log */
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "0123456789abcdef", 16) == NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "deadbeefcafebabe", 16) == NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "847291", 6) == NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "MySecretPass", 12) == NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "9988776655443322", 16) == NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "VMK=[REDACTED]", 14) != NULL);
    CHECK(memmem(log_out, HV_BLACKBOX_LOG_CAP, "status=ok", 9) != NULL);

    /* 4. Post-wipe verification: crash is GONE, second READ_AND_WIPE returns NO_CRASH */
    CHECK(hv_win_blackbox_hvc(&bb_next, HV_BLACKBOX_OP_QUERY, NULL, 0, NULL, &q) == HV_BB_OK);
    CHECK(!q.has_crash);
    CHECK(hv_win_blackbox_hvc(&bb_next, HV_BLACKBOX_OP_READ_AND_WIPE, g_dump_buf,
                              sizeof(g_dump_buf), &dlen, NULL) == HV_BB_ERR_NO_CRASH);

    /* 5. Corrupted RAMOOPS CRC32 on warm reboot is cleanly rejected and reset */
    CHECK(hv_win_blackbox_capture_panic(&bb_next, HV_PANIC_WDT_TIMEOUT, 1234ULL, 0u, 0x1000ULL, 0u,
                                        0u, 0u, 0u, 0u, pcs, 1u) == HV_BB_OK);
    g_ramoops_4m[sizeof(hv_blackbox_hdr_t) + 8] ^= 0xFFu;
    hv_win_blackbox_ctx_t bb_corrupt;
    CHECK(hv_win_blackbox_attach(&bb_corrupt, g_ramoops_4m, sizeof(g_ramoops_4m), 44ULL) ==
          HV_BB_OK);
    CHECK(!bb_corrupt.has_prior_crash);
}

/* ============================================================================
 * Suite 4: 3-Strike WDT A/B Rollback State Machine (HVC 0xC6000042)
 * ============================================================================ */

static void test_ab_3strike_wdt_rollback_and_confirm(void)
{
    hv_win_ab_state_t ab;
    hv_win_ab_init(&ab, 10ULL);
    CHECK(hv_win_ab_validate(&ab));

    /* Downgrade into Slot B (epoch 9 < 10) MUST be rejected */
    CHECK(hv_win_ab_stage_update(&ab, HV_AB_SLOT_B, 9ULL) == HV_BB_ERR_ROLLBACK);
    /* Overwriting active confirmed Slot A MUST be denied */
    CHECK(hv_win_ab_stage_update(&ab, HV_AB_SLOT_A, 11ULL) == HV_BB_ERR_DENIED);

    /* Stage broken OTA update into Slot B (epoch 11, TRIAL) */
    CHECK(hv_win_ab_stage_update(&ab, HV_AB_SLOT_B, 11ULL) == HV_BB_OK);

    /* 3 consecutive failed boots on Slot B (WDT expires at 120s, no BOOT_HEALTHY) */
    uint8_t chosen = 0xFFu;
    for (uint8_t strike = 1u; strike <= 3u; strike++) {
        CHECK(hv_win_ab_select_boot_slot(&ab, &chosen) == HV_BB_OK);
        CHECK(chosen == HV_AB_SLOT_B);
        CHECK(ab.trial_strikes == strike);
        CHECK(ab.wdt_armed == 1u);
        CHECK(!hv_win_ab_wdt_tick(&ab, 60u));
        CHECK(hv_win_ab_wdt_tick(&ab, 60u)); /* 120s WDT expired! */
    }

    /* 4th boot: automatic 3-strike fallback Slot B -> Slot A! */
    CHECK(hv_win_ab_select_boot_slot(&ab, &chosen) == HV_BB_OK);
    CHECK(chosen == HV_AB_SLOT_A);

    hv_boot_health_status_t hst;
    CHECK(hv_win_boot_health_hvc(&ab, HV_BOOT_HEALTH_OP_QUERY, &hst) == HV_BB_OK);
    CHECK(hst.active_slot == HV_AB_SLOT_A);
    CHECK(hst.slot_a_state == HV_AB_STATE_CONFIRMED);
    CHECK(hst.slot_b_state == HV_AB_STATE_INACTIVE);
    CHECK(hst.last_rollback_occurred);
    CHECK(hst.total_rollbacks == 1u);
    CHECK(hst.wdt_armed);
    CHECK(hst.min_rollback_epoch == 10ULL); /* Did NOT ratchet on failed Slot B! */

    /* AsiWinHealthSvc sends HVC 0xC6000042 BOOT_HEALTHY -> disarms WDT */
    CHECK(hv_win_boot_health_hvc(&ab, HV_BOOT_HEALTH_OP_CONFIRM, &hst) == HV_BB_OK);
    CHECK(!hst.wdt_armed);
    CHECK(!hv_win_ab_wdt_tick(&ab, 300u)); /* Disarmed WDT never expires */

    /* Stage GOOD update into Slot B (epoch 12, TRIAL) -> confirms on Strike 1! */
    CHECK(hv_win_ab_stage_update(&ab, HV_AB_SLOT_B, 12ULL) == HV_BB_OK);
    CHECK(hv_win_ab_select_boot_slot(&ab, &chosen) == HV_BB_OK);
    CHECK(chosen == HV_AB_SLOT_B);
    CHECK(hv_win_boot_health_hvc(&ab, HV_BOOT_HEALTH_OP_CONFIRM, &hst) == HV_BB_OK);
    CHECK(hst.active_slot == HV_AB_SLOT_B);
    CHECK(hst.slot_b_state == HV_AB_STATE_CONFIRMED);
    CHECK(hst.trial_strikes == 0u);
    CHECK(!hst.wdt_armed);
    CHECK(hst.min_rollback_epoch == 12ULL); /* Ratcheted upon CONFIRMED! */

    /* Attempting rollback back to epoch 11 into Slot A now REJECTED */
    CHECK(hv_win_ab_stage_update(&ab, HV_AB_SLOT_A, 11ULL) == HV_BB_ERR_ROLLBACK);

    /* Unknown HVC opcodes rejected */
    CHECK(hv_win_boot_health_hvc(&ab, 99ULL, NULL) == HV_BB_ERR_UNSUPPORTED);
}

int main(void)
{
    RUN_TEST(test_rfc8032_ed25519_vectors);
    RUN_TEST(test_asisig00_manifest_verification);
    RUN_TEST(test_ramoops_blackbox_warm_reboot_and_redaction);
    RUN_TEST(test_ab_3strike_wdt_rollback_and_confirm);

    printf("ALL %d/%d Blackbox & Ed25519 A/B suites PASSED (%d assertions)\n", g_tests_passed,
           g_tests_run, g_assertions);
    return 0;
}
