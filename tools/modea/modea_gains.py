# Mode A servo v4: gain/anti-windup/step-threshold sweep. python3 -I modea_gains.py
import random, math
def sim(x0, c, aw, thr, Kp=0.10, Ki=0.004, tau=1.0, lim=400.0, seed=3, T=600):
    rnd = random.Random(seed); dt = 0.024; x = x0; integ = 0.0; t = 0.0; tick = 0.0
    fe = me = None; bcn = 0.0; bt = -1.0; a = dt/(tau+dt); last_bad = 0.0; u = 0.0
    xs = []; us = []; steps = 0
    while t < T:
        mm = rnd.uniform(-2500, 2500); me = mm if me is None else me + a*(mm-me)
        if t - bt >= 0.5: bt = t; bcn = me
        fm = x + rnd.uniform(-2500, 2500); fe = fm if fe is None else fe + a*(fm-fe)
        if t - tick >= 0.1:
            tick = t; e = fe - bcn
            if abs(e) > thr: x -= e; fe -= e; e = 0; steps += 1
            raw = -Kp*e + integ
            sat = abs(raw) >= lim
            if not (aw and sat and (raw > 0) == (-e > 0)):   # conditional integration
                integ = max(-lim, min(lim, integ - Ki*e*0.1))
            u = max(-lim, min(lim, -Kp*e + integ))
            if t > 300: xs.append(x); us.append(u)
        x += (c + u)*dt; t += dt
        if abs(x) > 1000: last_bad = t
    mu = sum(us)/len(us)
    return last_bad, math.sqrt(sum(q*q for q in xs)/len(xs))/1000, math.sqrt(sum((q-mu)**2 for q in us)/len(us)), steps
for aw, thr in ((False, 12000), (True, 12000), (True, 8000)):
    worst = 0
    print(f"anti-windup={aw} step>{thr/1000:.0f}ms:")
    for x0 in (2000, 4000, 6000, 7500, -6000, 11000):
        row = []
        for c in (-50, 0, 50):
            s, rms, jit, st = sim(x0, c, aw, thr); worst = max(worst, s)
            row.append(f"{s:5.1f}s")
        print(f"   start {x0/1000:+5.1f}ms settle(c=-50/0/+50): {' '.join(row)}")
    s, rms, jit, st = sim(4000, 50, aw, thr, T=1800)
    print(f"   worst settle {worst:.1f}s | steady off_rms {rms*1000:.0f}us u_jit {jit:.0f}ppm")
