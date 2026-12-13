// Drive, kill motor_svc from the web view AND from the QNX shell (rover_killtest), and check that the
// recovery cards come from rover_wd's QNX message-passing history (they survive a page refresh).
import { open, text, sleep, vssh, check, done } from "./lib.mjs";
const { b, p, errors } = await open(540, 675);
const cards = async () => p.$$eval(".card", (c) => c.map((e) => e.innerText.replace(/\s+/g, " ")));

// drive forward, wheels must follow
await p.keyboard.down("w"); await sleep(2500);
const rpm = await p.evaluate(() => last.wheels.map((w) => w.rpm));
check("W drives all four wheels", rpm.every((r) => r > 50), JSON.stringify(rpm.map(Math.round)));
check("pill says ONLINE", /ONLINE|RECOVERED/.test(await text(p, "#pill")), await text(p, "#pill"));

// kill from the web view
const seq0 = await p.evaluate(() => (last.recoveries[0] || { seq: 0 }).seq);
await p.click("#btnKill");
await p.waitForFunction((n) => last.recoveries.length && last.recoveries[0].seq > n, { timeout: 8000 }, seq0);
await sleep(600);
let c1 = await cards();
check("a recovery card appeared for the UI kill", c1.length >= 1 && /^#\d+ \d+\.\d ?ms/.test(c1[0]), c1[0]);
check("card has detect, respawn, PIDs and ticks", /detect/.test(c1[0]) && /respawn/.test(c1[0]) && /PID \d+ → \d+/.test(c1[0]) && /ticks [\d,]+ → [\d,]+/.test(c1[0]), c1[0]);
check("pill shows RECOVERED with real ms", /RECOVERED \d+\.\d ms/.test(await text(p, "#pill")), await text(p, "#pill"));
const rec1 = await p.evaluate(() => last.recoveries[0]);
check("ticks kept counting while driving", rec1.preserved === 1 && rec1.ticks_after >= rec1.ticks_before && rec1.ticks_before > 100, `${rec1.ticks_before} → ${rec1.ticks_after}`);
await p.screenshot({ path: "shots/kill-from-ui.png" });

// kill from a QNX shell: the watchdog must append to the same history
const seqBefore = rec1.seq;
const out = vssh("cd /data/rover && ./rover_killtest 2");
check("rover_killtest kills recovered", /min .* max/.test(out));
await sleep(800);
const rec = await p.evaluate(() => last.recoveries.map((r) => r.seq));
check("history has the shell kills too (newest first)", rec[0] === seqBefore + 2 && rec[1] === seqBefore + 1 && rec[2] === seqBefore, JSON.stringify(rec));
const hist = vssh("cd /data/rover && ./rover_history");
check("rover_history (MsgSend client) lists them", new RegExp(`\\b${seqBefore + 2}\\b`).test(hist), hist.split("\n")[0]);

// refresh: cards come back from QNX, not from the page
await p.keyboard.up("w"); await p.keyboard.press("Space");
await p.reload(); await p.waitForFunction(() => document.querySelectorAll(".card").length > 0, { timeout: 8000 });
await sleep(500);
const after = await cards();
check("cards survive a page refresh", after.length >= 3 && /^#\d+/.test(after[0]) && after[0].startsWith(`#${seqBefore + 2}`), after[0]);
check("no empty-state text once history exists", (await p.$(".empty")) === null);
await p.screenshot({ path: "shots/after-refresh.png" });
console.log("page errors:", errors.length ? errors : "none");
check("no page errors", errors.length === 0);
await done(b);
