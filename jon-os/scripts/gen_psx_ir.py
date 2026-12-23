#!/usr/bin/env python3
"""
Generate authentic PlayStation 1 (PSX) SPU Hardware Reverb Impulse Responses (.wav).

Implements the exact Sony/Nocash psx-spx PlayStation 1 SPU Reverb engine:
  - Native 22,050 Hz stereo SPU reverb core with exact hardware ring-buffer offsets
  - Exact 39-tap symmetric half-band SPU resampling FIR filter
  - Official Sony PS1 SPU preset register tables (Hall, Space Echo, Studio Large, Room, Half Echo)

Output: 22,050 Hz, 16-bit signed stereo PCM RIFF WAVE files in jon-os/rootfs/audio/ir/
"""

import math
import os
import struct
import wave

SAMPLE_RATE = 22050

# Exact Sony PS1 SPU 39-tap half-band FIR filter coefficients (divided by 32768)
SPU_FIR39 = [
    -1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960, 0,
    10246, 16384, 10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35,
    0, -10, 0, 2, 0, -1
]

# Official Sony / Nocash psx-spx PS1 SPU Reverb Preset Tables
# Register order (32 x u16):
#  0:dAPF1  1:dAPF2  2:vIIR   3:vCOMB1 4:vCOMB2 5:vCOMB3 6:vCOMB4 7:vWALL
#  8:vAPF1  9:vAPF2 10:mLSAME 11:mRSAME 12:mLCOMB1 13:mRCOMB1 14:mLCOMB2 15:mRCOMB2
# 16:dLSAME 17:dRSAME 18:mLDIFF 19:mRDIFF 20:mLCOMB3 21:mRCOMB3 22:mLCOMB4 23:mRCOMB4
# 24:dLDIFF 25:dRDIFF 26:mLAPF1 27:mRAPF1 28:mLAPF2 29:mRAPF2 30:vLIN 31:vRIN
PSX_PRESETS = {
    "psx_hall": {
        "label": "PSX Hall",
        "size": 0xADE0,
        "max_sec": 2.4,
        "regs": [
            0x01A5, 0x0139, 0x6000, 0x5000, 0x4C00, 0xB800, 0xBC00, 0xC000,
            0x6000, 0x5C00, 0x15BA, 0x11BB, 0x14C2, 0x10BD, 0x11BC, 0x0DC1,
            0x11C0, 0x0DC3, 0x0DC0, 0x09C1, 0x0BC4, 0x07C1, 0x0A00, 0x06CD,
            0x09C2, 0x05C1, 0x05C0, 0x041A, 0x0274, 0x013A, 0x8000, 0x8000,
        ],
    },
    "psx_space_echo": {
        "label": "PSX Space Echo",
        "size": 0xF6C0,
        "max_sec": 2.7,
        "regs": [
            0x033D, 0x0231, 0x7E00, 0x5000, 0xB400, 0xB000, 0x4C00, 0xB000,
            0x6000, 0x5400, 0x1ED6, 0x1A31, 0x1D14, 0x183B, 0x1BC2, 0x16B2,
            0x1A32, 0x15EF, 0x15EE, 0x1055, 0x1334, 0x0F2D, 0x11F6, 0x0C5D,
            0x1056, 0x0AE1, 0x0AE0, 0x07A2, 0x0464, 0x0232, 0x8000, 0x8000,
        ],
    },
    "psx_studio_large": {
        "label": "PSX Studio Large",
        "size": 0x6FE0,
        "max_sec": 2.0,
        "regs": [
            0x00E3, 0x00A9, 0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680,
            0x5680, 0x52C0, 0x0DFB, 0x0B58, 0x0D09, 0x0A3C, 0x0BD9, 0x0973,
            0x0B59, 0x08DA, 0x08D9, 0x05E9, 0x07EC, 0x04B0, 0x06EF, 0x03D2,
            0x05EA, 0x031D, 0x031C, 0x0238, 0x0154, 0x00AA, 0x8000, 0x8000,
        ],
    },
    "psx_room": {
        "label": "PSX Room",
        "size": 0x26C0,
        "max_sec": 1.3,
        "regs": [
            0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80,
            0x5800, 0x5300, 0x04D6, 0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF,
            0x0334, 0x01B5, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
            0x0000, 0x0000, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000,
        ],
    },
    "psx_half_echo": {
        "label": "PSX Half Echo",
        "size": 0x3C00,
        "max_sec": 1.8,
        "regs": [
            0x0017, 0x0013, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0x8500,
            0x5F80, 0x54C0, 0x0371, 0x02AF, 0x02E5, 0x01DF, 0x02B0, 0x01D7,
            0x0358, 0x026A, 0x01D6, 0x011E, 0x012D, 0x00B1, 0x011F, 0x0059,
            0x01A0, 0x00E3, 0x0058, 0x0040, 0x0028, 0x0014, 0x8000, 0x8000,
        ],
    },
}


def s16_q15(reg_u16: int) -> float:
    val = reg_u16 - 0x10000 if reg_u16 >= 0x8000 else reg_u16
    return val / 32768.0


def apply_spu_fir(samples: list[float]) -> list[float]:
    """Apply the PS1 SPU 39-tap half-band anti-aliasing FIR filter (decimated response)."""
    # At 22,050 Hz, the effective SPU FIR low-pass coloration comes from the 44.1kHz
    # input+output 39-tap half-band filter; we upsample 2x, filter, and downsample 2x
    # to capture the exact hardware SPU frequency rolloff and phase response.
    n = len(samples)
    up = [0.0] * (n * 2)
    for i, v in enumerate(samples):
        up[i * 2] = v * 2.0

    half = len(SPU_FIR39) // 2
    filt = [0.0] * (n * 2)
    scale = 1.0 / 32768.0
    nz_taps = [(k - half, c * scale) for k, c in enumerate(SPU_FIR39) if c != 0]

    for i in range(n * 2):
        acc = 0.0
        for off, coeff in nz_taps:
            idx = i + off
            if 0 <= idx < n * 2:
                acc += up[idx] * coeff
        filt[i] = acc

    return [filt[i * 2] for i in range(n)]


def synth_psx_spu_ir(preset: dict) -> tuple[list[float], list[float]]:
    regs = preset["regs"]
    buf_len = preset["size"] // 2
    n_samples = int(preset["max_sec"] * SAMPLE_RATE)

    # Delay offsets in 16-bit halfwords (each register unit = 8 bytes = 4 halfwords)
    dAPF1   = regs[0] * 4
    dAPF2   = regs[1] * 4
    vIIR    = s16_q15(regs[2])
    vCOMB1  = s16_q15(regs[3])
    vCOMB2  = s16_q15(regs[4])
    vCOMB3  = s16_q15(regs[5])
    vCOMB4  = s16_q15(regs[6])
    vWALL   = s16_q15(regs[7])
    vAPF1   = s16_q15(regs[8])
    vAPF2   = s16_q15(regs[9])
    mLSAME  = regs[10] * 4
    mRSAME  = regs[11] * 4
    mLCOMB1 = regs[12] * 4
    mRCOMB1 = regs[13] * 4
    mLCOMB2 = regs[14] * 4
    mRCOMB2 = regs[15] * 4
    dLSAME  = regs[16] * 4
    dRSAME  = regs[17] * 4
    mLDIFF  = regs[18] * 4
    mRDIFF  = regs[19] * 4
    mLCOMB3 = regs[20] * 4
    mRCOMB3 = regs[21] * 4
    mLCOMB4 = regs[22] * 4
    mRCOMB4 = regs[23] * 4
    dLDIFF  = regs[24] * 4
    dRDIFF  = regs[25] * 4
    mLAPF1  = regs[26] * 4
    mRAPF1  = regs[27] * 4
    mLAPF2  = regs[28] * 4
    mRAPF2  = regs[29] * 4
    vLIN    = s16_q15(regs[30])
    vRIN    = s16_q15(regs[31])

    # Run in high-headroom float with gentle PS1 16-bit SPU clamping [-1.0, +1.0]
    # so the impulse response captures the exact delay-network topology & IIR damping
    # down to -80 dB without premature fixed-point truncation noise.
    ring = [0.0] * buf_len
    base = 0

    def rd(off: int) -> float:
        return ring[(base + off) % buf_len]

    def wr(off: int, val: float) -> None:
        if val > 1.0:
            val = 1.0
        elif val < -1.0:
            val = -1.0
        ring[(base + off) % buf_len] = val

    out_l = [0.0] * n_samples
    out_r = [0.0] * n_samples

    # Feed a clean unit impulse at t=0 (negative sign cancels vLIN=vRIN=-1.0 for positive onset)
    for t in range(n_samples):
        in_l = -0.85 if t == 0 else 0.0
        in_r = -0.85 if t == 0 else 0.0

        Lin = vLIN * in_l
        Rin = vRIN * in_r

        # Same-side reflections (1-pole IIR lowpass wall damping)
        prev_ls = rd(mLSAME - 1)
        wr(mLSAME, (Lin + rd(dLSAME) * vWALL - prev_ls) * vIIR + prev_ls)

        prev_rs = rd(mRSAME - 1)
        wr(mRSAME, (Rin + rd(dRSAME) * vWALL - prev_rs) * vIIR + prev_rs)

        # Different-side cross reflections (when enabled in preset)
        if mLDIFF != 0 or mRDIFF != 0:
            prev_ld = rd(mLDIFF - 1)
            wr(mLDIFF, (Lin + rd(dRDIFF) * vWALL - prev_ld) * vIIR + prev_ld)

            prev_rd = rd(mRDIFF - 1)
            wr(mRDIFF, (Rin + rd(dLDIFF) * vWALL - prev_rd) * vIIR + prev_rd)

        # Comb filter early echo taps
        Lout = (
            vCOMB1 * rd(mLCOMB1)
            + vCOMB2 * rd(mLCOMB2)
            + vCOMB3 * rd(mLCOMB3)
            + vCOMB4 * rd(mLCOMB4)
        )
        Rout = (
            vCOMB1 * rd(mRCOMB1)
            + vCOMB2 * rd(mRCOMB2)
            + vCOMB3 * rd(mRCOMB3)
            + vCOMB4 * rd(mRCOMB4)
        )

        # All-pass diffuser 1
        d1_l = rd(mLAPF1 - dAPF1)
        Lout = max(-1.0, min(1.0, Lout - vAPF1 * d1_l))
        wr(mLAPF1, Lout)
        Lout = max(-1.0, min(1.0, Lout * vAPF1 + d1_l))

        d1_r = rd(mRAPF1 - dAPF1)
        Rout = max(-1.0, min(1.0, Rout - vAPF1 * d1_r))
        wr(mRAPF1, Rout)
        Rout = max(-1.0, min(1.0, Rout * vAPF1 + d1_r))

        # All-pass diffuser 2
        d2_l = rd(mLAPF2 - dAPF2)
        Lout = max(-1.0, min(1.0, Lout - vAPF2 * d2_l))
        wr(mLAPF2, Lout)
        Lout = max(-1.0, min(1.0, Lout * vAPF2 + d2_l))

        d2_r = rd(mRAPF2 - dAPF2)
        Rout = max(-1.0, min(1.0, Rout - vAPF2 * d2_r))
        wr(mRAPF2, Rout)
        Rout = max(-1.0, min(1.0, Rout * vAPF2 + d2_r))

        out_l[t] = Lout
        out_r[t] = Rout

        base += 1
        if base >= buf_len:
            base = 0

    # Apply authentic PS1 SPU 39-tap half-band anti-aliasing coloration
    out_l = apply_spu_fir(out_l)
    out_r = apply_spu_fir(out_r)

    # Normalize peak to -1.5 dBFS (0.84)
    peak = max(max(abs(x) for x in out_l), max(abs(x) for x in out_r), 1e-9)
    gain = 0.84 / peak
    out_l = [x * gain for x in out_l]
    out_r = [x * gain for x in out_r]

    # Trim silence tail below -64 dB (keeping a smooth 60ms fade-out so zero end click)
    thresh = 0.00063
    last_nz = len(out_l) - 1
    while last_nz > SAMPLE_RATE // 4:
        if abs(out_l[last_nz]) >= thresh or abs(out_r[last_nz]) >= thresh:
            break
        last_nz -= 1

    # Add 40ms margin after threshold & clamp to preset max_sec
    end_idx = min(len(out_l), last_nz + int(0.04 * SAMPLE_RATE))
    out_l = out_l[:end_idx]
    out_r = out_r[:end_idx]

    fade_n = min(int(0.06 * SAMPLE_RATE), len(out_l) // 4)
    for i in range(fade_n):
        w = 0.5 * (1.0 + math.cos(math.pi * (i + 1) / fade_n))
        idx = len(out_l) - fade_n + i
        out_l[idx] *= w
        out_r[idx] *= w

    return out_l, out_r


def write_stereo_wav(path: str, left: list[float], right: list[float], rate: int) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    frames = bytearray(len(left) * 4)
    for i in range(len(left)):
        sl = max(-32767, min(32767, int(round(left[i] * 32767.0))))
        sr = max(-32767, min(32767, int(round(right[i] * 32767.0))))
        struct.pack_into("<hh", frames, i * 4, sl, sr)

    with wave.open(path, "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(bytes(frames))


def main() -> None:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    out_dir = os.path.normpath(os.path.join(script_dir, "..", "rootfs", "audio", "ir"))
    os.makedirs(out_dir, exist_ok=True)

    for name, preset in PSX_PRESETS.items():
        left, right = synth_psx_spu_ir(preset)
        wav_path = os.path.join(out_dir, f"{name}.wav")
        write_stereo_wav(wav_path, left, right, SAMPLE_RATE)

        n = len(left)
        dur = n / SAMPLE_RATE
        rms_l = math.sqrt(sum(x * x for x in left) / n)
        rms_r = math.sqrt(sum(x * x for x in right) / n)
        diff_rms = math.sqrt(sum((left[i] - right[i]) ** 2 for i in range(n)) / n)
        fsize = os.path.getsize(wav_path)
        print(
            f"Generated {name}.wav: {dur:.2f}s ({n} frames @ {SAMPLE_RATE}Hz, "
            f"{fsize} B) rmsL={rms_l:.4f} rmsR={rms_r:.4f} stereoDiff={diff_rms:.4f}"
        )


if __name__ == "__main__":
    main()
