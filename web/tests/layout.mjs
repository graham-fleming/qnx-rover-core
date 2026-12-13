// Layout check for the X timeline crops: tall 4:5 (540x675), taller (540x900), square 1:1 (600x600), and a desktop window.
// Fails if anything overflows the viewport, the page scrolls sideways, or text spills out of its box.
// Screenshots (2x) go to ../../session-2-shots/ when SHOTS_DIR is set, otherwise ./shots/.
import fs from "node:fs";
import { open, sleep, vssh, check, done } from "./lib.mjs";
const dir = process.env.SHOTS_DIR || "shots"; fs.mkdirSync(dir, { recursive: true });
const sizes = [["tall-540x675", 540, 675], ["tall-540x900", 540, 900], ["square-600x600", 600, 600], ["phone-390x844", 390, 844], ["desktop-1400x900", 1400, 900]];
for (const [name, w, h] of sizes) {
  const { b, p } = await open(w, h);
  await p.keyboard.down("w"); await sleep(800);
  if (name.startsWith("tall-540x675") || name.startsWith("square")) vssh("cd /data/rover && ./rover_killtest 4 >/dev/null");
  await sleep(1200);
  await p.keyboard.up("w");
  await p.screenshot({ path: `${dir}/${name}.png` });
  const r = await p.evaluate(() => {
    const vw = innerWidth, vh = innerHeight, bad = [];
    for (const el of document.querySelectorAll("#app > *, #app canvas, .card, .card *, #cpu span, button, button *, #pill, #top h1")) {
      const b = el.getBoundingClientRect(); if (!b.width || getComputedStyle(el).display === "none") continue;
      if (b.right > vw + 0.5 || b.left < -0.5) bad.push("x-overflow " + (el.id || el.className || el.tagName));
      if (el.scrollWidth > el.clientWidth + 1 && getComputedStyle(el).overflow === "visible" && el.children.length === 0 && el.tagName !== "CANVAS") bad.push("text spill " + (el.id || el.className || el.tagName));
      if (el.matches(".card .d") && el.scrollWidth > el.clientWidth + 1) bad.push("card line clipped " + el.innerText.slice(0, 40));
    }
    const app = document.getElementById("app").getBoundingClientRect();
    return { vw, vh, bad, hscroll: document.documentElement.scrollWidth > vw, vscroll: document.documentElement.scrollHeight > vh + 1, appBottom: Math.round(app.bottom), cards: [...document.querySelectorAll(".card")].filter((c) => getComputedStyle(c).display !== "none").length };
  });
  check(`${name}: nothing overflows horizontally`, r.bad.length === 0 && !r.hscroll, r.bad.join("; "));
  check(`${name}: fits without scrolling`, !r.vscroll, `scrollHeight vs ${r.vh}px viewport, ${r.cards} cards`);
  await b.close();
}
await done((await open(540, 675)).b);
