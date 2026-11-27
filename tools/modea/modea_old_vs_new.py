# Mode A servo: v3 (0.72.x, open loop) vs v4 (0.73.0 shipped constants). python3 -I modea_old_vs_new.py
# Mode A follower servo: plant + measurement model. Units: us, s, ppm.
# True offset x = follower audible content - master audible content (us).
# dx/dt = c + u   (c = crystal mismatch ppm, u = servo ppm; 1 ppm = 1 us/s)
import random, math
def run(law, c=+50.0, x0=4000.0, T=1200.0, seed=1):
    rnd = random.Random(seed); dt = 0.024          # one MP3 frame per write
    x = x0; u = 0.0; integ = 0.0; t = 0.0; meas = 0.0
    eh = []; tick = 0.0; ema = None; bcn = 0.0; bt = -1.0
    out = {}
    while t < T:
        # ---- measurement ------------------------------------------------
        noise_f = rnd.uniform(-2500, 2500)        # DMA descriptor phase
        if t - bt >= 0.5:                         # master beacon 2 Hz
            bt = t; bcn = rnd.uniform(-2500, 2500)
        if law == 'old':
            # counter = OUTPUT samples: advances at follower DAC rate only,
            # so it integrates c but NEVER sees u (the bug)
            meas += c * dt
            e = meas + noise_f - bcn
        else:
            e = x + noise_f - bcn
            if law == 'new':                      # EMA on phase, tau 1.0s (shipped)
                a = dt / (1.0 + dt)
                ema = e if ema is None else ema + a * (e - ema)
                e = ema
        # ---- controller at 10 Hz ---------------------------------------
        if t - tick >= 0.1:
            tick = t
            if law == 'old':
                eh.append(e); eh = eh[-5:]; med = sorted(eh)[len(eh)//2]
                if abs(med) > 120000: meas = 0; u = 0; integ = 0  # counter-only "resync"
                else:
                    pk = -med * 0.003; integ = max(-60, min(60, integ - med * 0.00006))
                    tgt = max(-150, min(150, pk + integ)); u += 0.30 * (tgt - u)
            else:
                Kp, Ki, LIM = 0.10, 0.004, 400.0       # the SHIPPED law (mp3_player.c MA_*)
                if abs(e) > 8000:                     # physical step: drop/hold
                    x -= e; ema -= e; e = 0
                raw = -Kp * e + integ                 # conditional-integration anti-windup
                if not (abs(raw) >= LIM and (raw > 0) == (-e > 0)):
                    integ = max(-LIM, min(LIM, integ - Ki * e * 0.1))
                u = max(-LIM, min(LIM, -Kp * e + integ))
        x += (c + u) * dt; t += dt
        for k in (10, 30, 60, 300, 1200):
            if k not in out and t >= k: out[k] = (x, u)
    return out
for law in ('old', 'new'):
    for c in (+50, -50, +5):
        o = run(law, c=c)
        print(f"{law:3s} c={c:+3d}ppm  " + "  ".join(
            f"t={k:>4}s: off={o[k][0]/1000:+8.2f}ms u={o[k][1]:+6.0f}" for k in sorted(o)))
