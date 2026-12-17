// Tether relay: upload the VAPID private key (already in secrets.local.json) as a Worker
// secret, so the Worker itself can send quiet alerts. Run once, from push-server:
//   node tools/setup-relay.mjs
import { readFileSync } from "node:fs";
import { spawnSync } from "node:child_process";

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
if (!cfg.vapidPrivateKey) { console.error("No vapidPrivateKey in secrets.local.json."); process.exit(1); }
console.log("Uploading VAPID_PRIVATE_KEY to the Worker...");
const r = spawnSync("npx wrangler secret put VAPID_PRIVATE_KEY", {
  input: cfg.vapidPrivateKey,
  stdio: ["pipe", "inherit", "inherit"],
  shell: true,
});
process.exit(r.status === 0 ? 0 : 1);
