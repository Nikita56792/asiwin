; SPDX-License-Identifier: BSD-2-Clause-Patent
;
; ARM64 leaf helper for Apple Silicon EL2 SMCCC64 VLink hypercalls (HVC #0).
;
; Why an explicit armasm64 leaf routine instead of MSVC __hvc():
;   MSVC ARM64 __hvc() returns unsigned int (32-bit) and reads its scalar
;   result from X8 (Hyper-V ABI), whereas m1n1 EL2 SMCCC64 handlers return
;   the full 64-bit result (including WEL2_VLINK_STATUS rx_avail in [63:32])
;   in X0.
;
; Standard Windows ARM64 C ABI:
;   uint64_t AsiWinVlinkHvcCall(uint64_t Fid, uint64_t Arg1, uint64_t Arg2);
;     Entry: X0 = Fid, X1 = Arg1, X2 = Arg2
;     Exit:  X0 = 64-bit hypervisor return value
;
;   uint64_t ApplePowerHvcCall4(uint64_t Fid, uint64_t Arg1, uint64_t Arg2, uint64_t Arg3);
;     Entry: X0 = Fid, X1 = Arg1, X2 = Arg2, X3 = Arg3
;     Exit:  X0 = 64-bit hypervisor return value (e.g. HV_WIN_HVC_SLEEP_CTRL 0xC6000037)
;   Preserves SP, LR, and all non-volatile registers.

        AREA |.text|, CODE, READONLY, ALIGN=2
        EXPORT AsiWinVlinkHvcCall
        EXPORT ApplePowerHvcCall4

AsiWinVlinkHvcCall PROC
        dmb     sy
        hvc     #0
        dmb     sy
        ret
        ENDP

ApplePowerHvcCall4 PROC
        dmb     sy
        hvc     #0
        dmb     sy
        ret
        ENDP

        END
