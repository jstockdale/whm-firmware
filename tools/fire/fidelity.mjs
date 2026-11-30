// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
//
// THE FLAMES ARE HERS (0.76.0): Naomi Most's own furnace.js (tools/fire/
// naomi/, her web/js at 758f0c0, unmodified, MIT) draws onto a recording
// canvas sized so her grid is a panel's - 48 x 53 cells of 5 px, the
// furnace with its frame on 64 x 64 - for a sweep of inputs. One line a
// case: the numbers her draw() used, then her flame and coal cells.
// fire_host's `fidelity` draws the same cells with fire_core.c and
// compares.  usage: node tools/fire/fidelity.mjs | fire_host fidelity
import { draw, makeFireState } from "./naomi/furnace.js";
import { seedersToHeat } from "./naomi/sources.js";

const W = 400, H = 450;            // her inset box (not fill): see below
const fx = W * 0.14, fy = H * 0.1, fw = W * 0.72, fh = H * 0.8;
const areaX = fx + fw * 0.08, areaW = fw * 0.84;
const baseY = fy + fh * 0.84, areaTop = fy + fh * 0.1;
const cell = Math.max(5, areaW / 72);
const FW = Math.floor(areaW / cell), FH = Math.max(6, Math.floor((baseY - areaTop) / cell));
if (cell !== 5 || FW !== 48 || FH !== 53) throw new Error(`grid ${FW}x${FH} cell ${cell}`);
const X0 = Math.floor(areaX), B0 = Math.floor(baseY);   // 79, 347

function recorder() {
  const rects = [];
  const ctx = {
    fillStyle: "#000", strokeStyle: "#000", lineWidth: 1, globalAlpha: 1,
    clearRect() {}, beginPath() {}, moveTo() {}, arcTo() {}, closePath() {},
    fill() {}, stroke() {}, save() {}, restore() {}, clip() {},
    createRadialGradient() { return { addColorStop() {} }; },
    fillRect(x, y, w, h) { rects.push({ x, y, w, h, c: this.fillStyle, a: this.globalAlpha }); },
  };
  return { ctx, rects };
}

Math.random = () => 0.999;          // her sparks and smoke: not compared
const MAX = 5 * 1024 * 1024;
const out = [];
let cases = 0;
const vigors = [0.16, 0.3, 0.55, 0.8, 1.0];
const peersL = [0, 1, 2, 3, 5, 7, 9, 12, 16, 20, 25, 30, 40, 48, 60];  // the coal index's
const fracs = [0, 0.1, 0.3, 0.5, 0.75, 0.97, 1];                       // every rounding
const peaks = [0.05, 0.2, 0.4, 0.7, 1.0];
const frames = [0, 1, 7, 100, 1001, 54321];
for (const done of [false, true])
for (const v of vigors) for (const peers of peersL) for (const frac of fracs)
for (const pk of peaks) for (const frame of frames) {
  if (done && (v !== 0.55 || pk !== 0.4)) continue;     // done: a slice
  const st = makeFireState();
  st.maxRateMBs = 5;
  const p = { fraction: frac, rate_bps: v * MAX, peers, done, up_peers: 0, id: 7, name: "x" };
  st.spread.set("id:7", { frac, peak: pk });
  const { ctx, rects } = recorder();
  draw(ctx, p, frame, W, H, st);
  // the numbers her draw() used (furnace.js, verbatim)
  const heat = seedersToHeat(p.peers);
  const vigor = done ? 0 : Math.max(0.16, Math.min(1, p.rate_bps / MAX));
  const peak = st.spread.get("id:7").peak;           // after her ratchet step
  const t = frame * (0.07 + 0.2 * heat);
  const bucket = Math.floor(frame / 3);
  const flame = new Array(FW * FH).fill("-");
  const coal = new Array(FW * 2).fill("-");
  for (const r of rects) {
    if (r.w !== 4 || r.a !== 1 || typeof r.c !== "string" || r.c[0] !== "#") continue;
    const x = (r.x - X0) / 5;
    if (!Number.isInteger(x) || x < 0 || x >= FW) continue;
    if (r.h === 5 && (r.y === B0 || r.y === B0 + 5)) {
      coal[(r.y - B0) / 5 * FW + x] = r.c.slice(1);
      continue;
    }
    const rfb = Math.floor((B0 - 1 - r.y) / 5);   // full: y = 342 - 5 rfb; tip: up to 346
    if (rfb < 0 || rfb >= FH) continue;
    const tip = r.y !== B0 - 5 - 5 * rfb || r.h < 4;
    flame[rfb * FW + x] = r.c.slice(1) + (tip ? "t" : "");
  }
  out.push([vigor, heat, frac, peak, t, bucket, done ? 1 : 0].map(String).join(" ") +
           " " + flame.join(",") + " " + coal.join(","));
  cases++;
}
process.stdout.write(out.join("\n") + "\n");
process.stderr.write(`fidelity.mjs: ${cases} cases of her furnace.js, grid ${FW}x${FH}\n`);
