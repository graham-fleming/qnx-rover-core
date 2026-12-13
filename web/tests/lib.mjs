// Shared helpers for the Rover Core web tests.
import puppeteer from "puppeteer-core";
import { execSync } from "node:child_process";
import fs from "node:fs";
fs.mkdirSync("shots", { recursive: true });

export const URL = process.env.ROVER_URL || "http://127.0.0.1:8090/";
export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
// Run a command inside the QNX VM (ssh on localhost:2222). Override with VSSH=/path/to/script.
const VSSH = process.env.VSSH || "ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=10 -o LogLevel=ERROR -p 2222 root@127.0.0.1";
export const vssh = (c) => execSync(`${VSSH} '${c}'`).toString().trim();

let fails = 0;
export const check = (name, ok, extra = "") => { console.log(`${ok ? "PASS" : "FAIL"}  ${name}${extra ? "  " + extra : ""}`); if (!ok) fails++; };
export const done = (b) => b.close().then(() => { console.log(fails ? `\n${fails} check(s) FAILED` : "\nall checks passed"); process.exit(fails ? 1 : 0); });

export async function open(width = 540, height = 675) {
  const b = await puppeteer.launch({ executablePath: process.env.CHROME || "/usr/bin/google-chrome", headless: "new", args: ["--no-sandbox"] });
  const p = await b.newPage();
  const errors = [];
  p.on("pageerror", (e) => errors.push(e.message));
  p.on("console", (m) => m.type() === "error" && errors.push(m.text()));
  await p.setViewport({ width, height, deviceScaleFactor: 2 });
  await p.goto(URL);
  await p.waitForFunction(() => /ONLINE|HOGS|RECOVERED/.test(document.getElementById("pill").textContent), { timeout: 15000 });
  return { b, p, errors };
}
export const text = (p, sel) => p.$eval(sel, (e) => e.innerText);
