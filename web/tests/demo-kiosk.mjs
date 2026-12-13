// Demo kiosk mode: D / the Demo button / ?demo=1 start a 5-step loop of real QNX commands
// (~31 s per cycle). Any manual control stops it. Also checks the layout with the demo strip visible.
import fs from "node:fs";
import { open, text, sleep, check, done } from "./lib.mjs";
const dir = process.env.SHOTS_DIR || "shots"; fs.mkdirSync(dir, { recursive: true });
const tapD = async (p) => { await p.keyboard.down("d"); await sleep(60); await p.keyboard.up("d"); };
const state = (p) => p.evaluate(() => ({ on: demo.on, step: demo.step + 1, cycle: demo.cycle, strip: getComputedStyle($("demo")).display,
  cap: $("demoCap").textContent, cls: $("demo").className, hogs: last.cpu.hogs, prio: last.cpu.ctl_prio, rpm: last.wheels.map((w) => Math.round(w.rpm)),
  targets: last.wheels.map((w) => Math.round(w.target)), seq: (last.recoveries[0] || { seq: 0 }).seq }));
const cmdsSince = (p, t0) => p.evaluate((t) => demo.cmds.filter((c) => c.t >= t).map((c) => `${c.step}:${c.cmd}`), t0);

const { b, p, errors } = await open(540, 675);
let s = await state(p);
check("demo is off by default (no ?demo=1)", !s.on && s.strip === "none", JSON.stringify(s));

// hold D = turn right, as before (left wheels faster than right)
await p.keyboard.down("d"); await sleep(1200);
s = await state(p);
check("holding D still turns right and does not start the demo", !s.on && s.targets[0] > 0 && s.targets[1] < 0, JSON.stringify(s.targets));
await p.keyboard.up("d"); await sleep(300);
check("releasing held D stops the turn", (await state(p)).targets.every((t) => t === 0), JSON.stringify((await state(p)).targets));

// tap D = start demo
const seq0 = (await state(p)).seq;
const t0 = await p.evaluate(() => performance.now());
await tapD(p); await sleep(300);
s = await state(p);
check("tapping D starts demo mode, step 1/5", s.on && s.step === 1 && s.strip !== "none", `${s.step} "${s.cap}"`);
check("Demo button shows active", await p.$eval("#btnDemo", (e) => e.classList.contains("on")));

// follow one full cycle + the start of the next
const seen = []; const shots = { 1: 3000, 2: 3000, 3: 3500, 4: 4000, 5: 1500 };
const shotDone = new Set(); const stepStart = {}; const late = {}; let killStepSeq = null;
const tStart = Date.now();
while (Date.now() - tStart < 45000) {
  s = await state(p);
  if (seen[seen.length - 1] !== `${s.cycle}/${s.step}`) { seen.push(`${s.cycle}/${s.step}`); stepStart[`${s.cycle}/${s.step}`] = Date.now(); console.log(`   t+${((Date.now() - tStart) / 1000).toFixed(1)}s  cycle ${s.cycle} step ${s.step}  "${s.cap}"  hogs ${s.hogs} prio ${s.prio} rpm ${s.rpm}`); }
  const key = `${s.cycle}/${s.step}`;
  if (s.cycle === 1 && !shotDone.has(s.step) && Date.now() - stepStart[key] > shots[s.step]) {
    shotDone.add(s.step);
    if (s.step === 2) killStepSeq = s.seq;
    const late0 = await p.evaluate(() => last.ctl.late); await sleep(2000); late[s.step] = (await p.evaluate(() => last.ctl.late)) - late0;
    await p.screenshot({ path: `${dir}/demo-step${s.step}-540x675.png` });
    if (s.step === 1) check("step 1: driving forward, hogs off, prio 50", s.rpm.every((r) => r > 80) && s.hogs === 0 && s.prio === 50, JSON.stringify(s.rpm));
    if (s.step === 3) check("step 3: hogs on, loop still prio 50", s.hogs === 2 && s.prio === 50 && s.rpm.every((r) => r > 60), `hogs ${s.hogs} prio ${s.prio} rpm ${s.rpm}`);
    if (s.step === 4) check("step 4: hogs on, loop dropped to prio 10", s.hogs === 2 && s.prio === 10, `hogs ${s.hogs} prio ${s.prio}`);
    if (s.step === 5) check("step 5: hogs off, prio 50 again", s.hogs === 0 && s.prio === 50, `hogs ${s.hogs} prio ${s.prio}`);
  }
  if (s.cycle === 2 && s.step === 1 && Date.now() - stepStart[key] > 1500) break;
  await sleep(200);
}
check("cycles 1/5 → 2/5 → 3/5 → 4/5 → 5/5 → 1/5", seen.slice(0, 6).join(" ") === "1/1 1/2 1/3 1/4 1/5 2/1", seen.join(" "));
check("step 2 really killed motor_svc (new recovery card from rover_wd)", killStepSeq > seq0, `seq ${seq0} → ${killStepSeq}`);
check("step 3 (hogs, prio 50): few late ticks", late[3] !== undefined && late[3] < 25, `${late[3]} late in 2 s`);
check("step 4 (hogs, prio 10): many late ticks", late[4] > 60, `${late[4]} late in 2 s`);
const cmds = await cmdsSince(p, t0);
for (const c of ["2:kill motor", "3:hog on", "4:ctlprio 10", "5:ctlprio 50", "5:hog off"]) check(`demo sent real command "${c.split(":")[1]}" in step ${c[0]}`, cmds.includes(c));
check("drive commands are refreshed while driving", cmds.filter((c) => c.endsWith("drive 150 150 150 150")).length >= 4, `${cmds.filter((c) => c.includes("drive")).length} drive commands`);
const cycleMs = stepStart["2/1"] - stepStart["1/1"];
check("one cycle is about 30–32 s", cycleMs > 29500 && cycleMs < 33500, `${(cycleMs / 1000).toFixed(1)} s`);

// manual input wins: W while the demo drives
await p.keyboard.down("w"); await sleep(500);
s = await state(p);
check("pressing W exits demo mode and keeps driving", !s.on && s.strip === "none" && s.rpm.every((r) => r > 80), JSON.stringify(s.rpm));
await p.keyboard.up("w"); await sleep(400);
s = await state(p);
check("strip hidden again, rover stopped after W released", s.strip === "none" && s.targets.every((t) => t === 0), JSON.stringify(s.targets));

// stop with the button mid-step 4 restores a clean state
await p.click("#btnDemo");
await p.waitForFunction(() => demo.on && demo.step === 3, { timeout: 25000 });
await sleep(1500);
await p.click("#btnDemo"); await sleep(1500);
s = await state(p);
check("Demo button again stops demo and restores: hogs off, prio 50, stopped", !s.on && s.hogs === 0 && s.prio === 50 && s.targets.every((t) => t === 0) && s.rpm.every((r) => Math.abs(r) < 5), JSON.stringify(s));

// Kill button during the demo exits it and still kills
await tapD(p); await sleep(1500);
const seqA = (await state(p)).seq;
await p.keyboard.press("k"); await sleep(1500);
s = await state(p);
check("K exits demo mode and the kill still happens", !s.on && s.seq > seqA && s.hogs === 0 && s.prio === 50, `seq ${seqA} → ${s.seq}`);

// ?demo=1 auto-starts
await p.goto(new URL("?demo=1", p.url()).href);
await p.waitForFunction(() => typeof demo !== "undefined" && demo.on, { timeout: 15000 }).catch(() => {});
await sleep(2500);
s = await state(p);
check("?demo=1 starts demo mode on load", s.on && s.strip !== "none", `step ${s.step}`);
await p.keyboard.press(" "); await sleep(1200);
s = await state(p);
check("Space exits demo mode and stops the rover", !s.on && s.targets.every((t) => t === 0) && s.hogs === 0 && s.prio === 50, JSON.stringify(s));
check("no page errors", errors.length === 0, errors.join("; "));
await b.close();

// layout with the demo strip visible, in each phase, at the X crops
const overflow = (p) => p.evaluate(() => {
  const vw = innerWidth, vh = innerHeight, bad = [];
  for (const el of document.querySelectorAll("#app > *, #app canvas, .card, .card *, #cpu span, button, button *, #pill, #top h1, #demo *")) {
    const r = el.getBoundingClientRect(); if (!r.width || getComputedStyle(el).display === "none") continue;
    if (r.right > vw + 0.5 || r.left < -0.5) bad.push("x-overflow " + (el.id || el.className || el.tagName));
    if (r.bottom > vh + 0.5) bad.push("below viewport " + (el.id || el.className || el.tagName));
    if (el.scrollWidth > el.clientWidth + 1 && el.children.length === 0 && el.tagName !== "CANVAS" && el.tagName !== "I") bad.push("text spill " + (el.id || el.className || el.tagName));
  }
  return { bad, hscroll: document.documentElement.scrollWidth > vw, vscroll: document.documentElement.scrollHeight > vh + 1 };
});
for (const [name, w, h] of [["tall-540x675", 540, 675], ["square-600x600", 600, 600], ["phone-390x844", 390, 844], ["desktop-1400x900", 1400, 900]]) {
  const { b, p } = await open(w, h);
  await p.click("#btnDemo");
  const badAll = []; let stripSeen = 0; const shot = new Set();
  const t = Date.now();
  while (Date.now() - t < 32000) {
    const st = await p.evaluate(() => demo.step + 1);
    if (await p.evaluate(() => getComputedStyle($("demo")).display !== "none")) stripSeen++;
    await sleep(1200);
    const r = await overflow(p);
    if (r.bad.length || r.hscroll || r.vscroll) badAll.push(`step ${st}: ${[...r.bad, r.hscroll ? "hscroll" : "", r.vscroll ? "vscroll" : ""].filter(Boolean).join(", ")}`);
    if (!shot.has(st) && (st === 2 || st === 4)) { shot.add(st); await p.screenshot({ path: `${dir}/demo-${name}-step${st}.png` }); }
    if (st === 5 && shot.has(4)) { await sleep(1500); await p.screenshot({ path: `${dir}/demo-${name}-step5.png` }); break; }
  }
  check(`${name}: demo strip visible`, stripSeen > 5);
  check(`${name}: no overflow or scrolling with the demo strip in any phase`, badAll.length === 0, [...new Set(badAll)].join(" | "));
  await p.click("#btnDemo"); await sleep(1500);
  const clean = await state(p);
  check(`${name}: stopped clean (hogs off, prio 50)`, !clean.on && clean.hogs === 0 && clean.prio === 50);
  await b.close();
}
await done((await open(540, 675)).b);
