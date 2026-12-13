"""Generate host_sim/synth_old.c: the pre-fix audio chain, for A/B comparison.

It takes the current firmware synth.c and reverts the four HiFi fixes
(FX position, limiter lookahead, FX level plan, rounding+dither) so the two
chains can be rendered from the same .sf2 and .mid and measured side by side.
"""
import io, os, sys

SRC = r"E:\AI_PROD\cardputer-sf2-player-v0.7-release\cardputer-sf2-player\firmware\main\synth.c"
DST = r"E:\AI_PROD\cardputer-sf2-player-v0.7-release\cardputer-sf2-player\host_sim\synth_old.c"

NEW_DECL = """static volatile int32_t s_master = 127;   /* sysex master volume, 0..127 */
static float            s_gain = 1.0f;    /* limiter gain, held across blocks */
static uint32_t         s_rnd = 0x2545F491u; /* dither LCG state */"""

OLD_DECL = """static volatile int32_t s_master = 127;   /* sysex master volume, 0..127 */
static float            s_gain = 1.0f;    /* limiter gain, per block */
static float            s_gain_prev = 1.0f;"""

NEW_FX_HEAD = """/* Runs on the post-mix accumulator, before the limiter, so the limiter also
 * guards the wet path. `send` is the (L+R)/2 send already scaled into the FX
 * domain (see FX_SEND_SHIFT); wet is accumulated in that same domain and
 * scaled back up by FX_WET_INV when it is folded into the channels. */
static inline void fx_process(int32_t *l, int32_t *r, int32_t send)
{
    int32_t wet = 0;
"""

OLD_FX_HEAD = """/* runs inside the sample loop, in place on the post-gain accumulator */
static inline void fx_process(int32_t *l, int32_t *r)
{
    int32_t send = (*l + *r) >> 1;
"""

NEW_OUT = """    int32_t master = s_master;

    /* ---- fx, fed from the mix and folded back BEFORE the limiter.
     * It used to run after the limiter, so every wet% on top of an already
     * limited signal went straight into the int16 clamp: with two or three
     * effects on, the output was clipped no matter what the limiter did. */
    if (s_echo_on || s_rev_on || s_chorus_on || s_flanger_on ||
        s_delay_on || s_trem_on) {
        for (int i = 0; i < frames; i++) {
            int32_t send = (acc_l[i] + acc_r[i]) >> FX_SEND_SHIFT;
            /* soft knee: a loud chord compresses the send instead of
               slamming the delay lines into fx_sat() */
            if (send > FX_SEND_KNEE) {
                send = FX_SEND_KNEE + ((send - FX_SEND_KNEE) >> 1);
            } else if (send < -FX_SEND_KNEE) {
                send = -FX_SEND_KNEE + ((send + FX_SEND_KNEE) >> 1);
            }
            if (send > FX_SEND_MAX) {
                send = FX_SEND_MAX;
            } else if (send < -FX_SEND_MAX) {
                send = -FX_SEND_MAX;
            }
            fx_process(&acc_l[i], &acc_r[i], send);
        }
    }

    if (master < 127) {
        for (int i = 0; i < frames; i++) {
            acc_l[i] = acc_l[i] * master / 127;
            acc_r[i] = acc_r[i] * master / 127;
        }
    }

    /* ---- lookahead peak limiter over the final signal.
     * Three passes, and the third one is a hard guarantee: no output sample
     * can ever exceed LIM_CEIL.
     *   req : the gain this exact sample needs
     *   env : sliding minimum of req over the next LIM_LOOKAHEAD samples, so
     *         the gain is already down before the peak arrives
     *   avg : moving average of env over the same window, which turns the
     *         step into a ~1 ms ramp that still satisfies req at every sample
     * The old limiter measured this block but applied the PREVIOUS block's
     * gain, so the one block that actually overshot was the one that got hard
     * clipped - which is why loud passages sounded broken up. */
    static float req[MIX_FRAMES];
    static float env[MIX_FRAMES];
    for (int i = 0; i < frames; i++) {
        int32_t a = acc_l[i] < 0 ? -acc_l[i] : acc_l[i];
        int32_t b = acc_r[i] < 0 ? -acc_r[i] : acc_r[i];
        if (b > a) {
            a = b;
        }
        req[i] = a > LIM_CEIL ? (float)LIM_CEIL / (float)a : 1.0f;
    }
    for (int i = frames - 1; i >= 0; i--) {
        float mn = req[i];
        for (int j = 1; j <= LIM_LOOKAHEAD && i + j < frames; j++) {
            if (req[i + j] < mn) {
                mn = req[i + j];
            }
        }
        env[i] = mn;
    }

    /* pause / resume fade, ~4 ms, so freezing never clicks */
    float ftarget = s_freeze ? 0.0f : 1.0f;
    float fstep = 1.0f / 176.0f;
    float fd = s_fade;
    float g = s_gain;
    float acc_env = 0.0f;

    for (int i = 0; i < frames; i++) {
        /* moving average over the window ending here (window <= lookahead,
           so the average can never exceed this sample's own requirement) */
        acc_env += env[i];
        if (i >= LIM_LOOKAHEAD) {
            acc_env -= env[i - LIM_LOOKAHEAD];
        }
        int wn = i < LIM_LOOKAHEAD ? i + 1 : LIM_LOOKAHEAD;
        float target = acc_env / (float)wn;
        if (target < g) {
            g = target;                                  /* instant attack */
        } else {
            g += (target - g) * LIM_RELEASE;             /* ~120 ms release */
        }
        if (g > req[i]) {
            g = req[i];                                  /* hard guarantee */
        }

        if (fd < ftarget) {
            fd += fstep;
            if (fd > ftarget) {
                fd = ftarget;
            }
        } else if (fd > ftarget) {
            fd -= fstep;
            if (fd < ftarget) {
                fd = ftarget;
            }
        }
        float fg = g * fd;
        float fl = (float)acc_l[i] * fg;
        float fr = (float)acc_r[i] * fg;
        /* round instead of truncate: truncating a decaying tail leaves a
           1 LSB sawtooth that reads as grit in a quiet passage */
        int32_t l = (int32_t)(fl + (fl >= 0.0f ? 0.5f : -0.5f));
        int32_t r = (int32_t)(fr + (fr >= 0.0f ? 0.5f : -0.5f));
        /* TPDF dither, +-1 LSB, on real signal only (digital silence stays
           silent so pause is not a noise floor) */
        if (l > 2 || l < -2 || r > 2 || r < -2) {
            s_rnd = s_rnd * 1664525u + 1013904223u;
            int32_t d = (int32_t)((s_rnd >> 16) & 1) - (int32_t)((s_rnd >> 17) & 1);
            l += d;
            r += d;
        }
        if (l > 32767) {
            l = 32767;
        } else if (l < -32768) {
            l = -32768;
        }
        if (r > 32767) {
            r = 32767;
        } else if (r < -32768) {
            r = -32768;
        }
        out[i * 2] = (int16_t)l;
        out[i * 2 + 1] = (int16_t)r;
    }
    s_gain = g;"""

OLD_OUT = """    int32_t master = s_master;

    /* block peak limiter over both channels: a fixed soft knee coloured
       everything (dense GM files sat on the knee the whole time). Measure,
       then ride a smoothed gain, so quiet passages keep their dynamics. */
    int32_t peak = 0;
    for (int i = 0; i < frames; i++) {
        int32_t a = acc_l[i] < 0 ? -acc_l[i] : acc_l[i];
        int32_t b = acc_r[i] < 0 ? -acc_r[i] : acc_r[i];
        if (b > a) {
            a = b;
        }
        if (a > peak) {
            peak = a;
        }
    }
    float target = peak > 30000 ? 30000.0f / (float)peak : 1.0f;
    if (target < s_gain) {
        s_gain = target;                      /* fast attack, no overshoot */
    } else {
        s_gain += (target - s_gain) * 0.25f;  /* ~12 ms release */
    }
    float g = s_gain_prev;                    /* ramp from the previous block */
    float dg = (s_gain - s_gain_prev) / (float)frames;
    s_gain_prev = s_gain;

    /* pause / resume fade, ~4 ms, so freezing never clicks */
    float ftarget = s_freeze ? 0.0f : 1.0f;
    float fstep = 1.0f / 176.0f;
    float fd = s_fade;

    for (int i = 0; i < frames; i++) {
        if (fd < ftarget) {
            fd += fstep;
            if (fd > ftarget) {
                fd = ftarget;
            }
        } else if (fd > ftarget) {
            fd -= fstep;
            if (fd < ftarget) {
                fd = ftarget;
            }
        }
        int32_t l = (int32_t)((float)acc_l[i] * g * fd);
        int32_t r = (int32_t)((float)acc_r[i] * g * fd);
        g += dg;
        if ((s_echo_on || s_rev_on || s_chorus_on || s_flanger_on ||
             s_delay_on || s_trem_on) && fd > 0.02f) {
            fx_process(&l, &r);
        }
        if (master < 127) {
            l = l * master / 127;
            r = r * master / 127;
        }
        if (l > 32767) {
            l = 32767;
        } else if (l < -32768) {
            l = -32768;
        }
        if (r > 32767) {
            r = 32767;
        } else if (r < -32768) {
            r = -32768;
        }
        out[i * 2] = (int16_t)l;
        out[i * 2 + 1] = (int16_t)r;
    }"""
OLD_FX_BODIES = [
    ("""        wet += (d * (int32_t)s_fx_wet[1]) / 300;""",
     """        int32_t w = (d * (int32_t)s_fx_wet[1]) / 100;
        *l += w; *r += w;"""),
    ("""        wet += (d * (int32_t)s_fx_wet[4]) / 220;""",
     """        int32_t w = (d * (int32_t)s_fx_wet[4]) / 100;
        *l += w; *r += w;"""),
    ("""        wet += ((int32_t)s_chorus_buf[rp] * (int32_t)s_fx_wet[2]) / 200;""",
     """        int32_t w = ((int32_t)s_chorus_buf[rp] * (int32_t)s_fx_wet[2]) / 100;
        *l += w; *r += w;"""),
    ("""        wet += (d * (int32_t)s_fx_wet[3]) / 290;""",
     """        int32_t w = (d * (int32_t)s_fx_wet[3]) / 100;
        *l += w; *r += w;"""),
    ("""        /* 4 combs, each with a 1/(1-0.82) = 5.5x resonance gain, plus the
           send/return scaling: normalise so the tail lands at wet% of the
           dry level instead of riding the saturator */
        acc /= 44;""",
     """        acc >>= 2;"""),
    ("""        wet += (acc * (int32_t)s_fx_wet[0]) / 100;""",
     """        int32_t w = (acc * (int32_t)s_fx_wet[0]) / 100;
        *l += w; *r += w;"""),
    ("""    wet *= FX_WET_INV;
    *l += wet;
    *r += wet;

    /* --- tremolo: amplitude modulation of the dry signal, wet% = depth --- */""",
     """    /* --- tremolo: amplitude modulation, wet% = depth --- */"""),
]


def main():
    src = io.open(SRC, encoding="utf-8").read()
    out = src

    def rep(old, new, what):
        nonlocal out
        if out.count(old) != 1:
            print("FAIL %s: found %d occurrences" % (what, out.count(old)))
            sys.exit(1)
        out = out.replace(old, new)

    rep(NEW_DECL, OLD_DECL, "declarations")
    rep(NEW_FX_HEAD, OLD_FX_HEAD, "fx_process head")
    for a, b in OLD_FX_BODIES:
        rep(a, b, "fx body: " + a.strip().splitlines()[0][:40])
    rep(NEW_OUT, OLD_OUT, "output stage")

    io.open(DST, "w", encoding="utf-8", newline="\n").write(out)
    print("wrote %s (%d bytes)" % (DST, len(out)))


main()
