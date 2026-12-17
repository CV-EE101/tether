// Tether: create the companion app's server token. Run from the push-server folder:
//   node tools/setup-app-token.mjs
// Saves appToken in secrets.local.json, uploads APP_TOKEN to the Worker, and prints
// the token to type into the companion app's Server section. Never paste it into a chat.

import { randomInt } from "node:crypto";
import { readFileSync, writeFileSync, existsSync } from "node:fs";
import { spawnSync } from "node:child_process";

if (!existsSync("secrets.local.json")) {
  console.error("secrets.local.json not found. Run setup-secrets first, from the push-server folder.");
  process.exit(1);
}
const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
if (cfg.appToken && !process.argv.includes("--force")) {
  console.error("An app token already exists. Re-run with --force to replace it (the app must be updated too).");
  process.exit(1);
}

const ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
const token = Array.from({ length: 16 }, () => ALPHABET[randomInt(ALPHABET.length)]).join("");

console.log("Uploading APP_TOKEN to the Worker...");
const r = spawnSync("npx wrangler secret put APP_TOKEN", {
  input: token,
  stdio: ["pipe", "inherit", "inherit"],
  shell: true,
});
if (r.status !== 0) {
  console.error("Upload failed. Fix the error above and run this again.");
  process.exit(1);
}

cfg.appToken = token;
writeFileSync("secrets.local.json", JSON.stringify(cfg, null, 2));
console.log("\nDone. Server URL and token for the Tether app (do not share the token):");
console.log(`\n    URL:   ${cfg.workerUrl}`);
console.log(`    Token: ${token}\n`);
