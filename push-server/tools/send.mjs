// Tether checkpoint 02: send one labeled quiet test push to the enrolled iPhone.
//   node tools/send.mjs 01
// Prints only the trial label, time, push service host and result code.
// HTTP 201 means the push service accepted it, not that the phone showed it.

import { setVapidDetails, sendNotification } from "web-push";
import { readFileSync, appendFileSync, existsSync } from "node:fs";

const label = (process.argv[2] || "").trim();
if (!/^[A-Za-z0-9-]{1,12}$/.test(label)) {
  console.error("Usage: node tools/send.mjs <trial label>, for example: node tools/send.mjs 01");
  process.exit(1);
}
if (!existsSync("secrets.local.json")) {
  console.error("secrets.local.json not found. Run this from the project folder after setup-secrets.");
  process.exit(1);
}

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));

const res = await fetch(`${cfg.workerUrl}/api/subscription`, {
  headers: { authorization: `Bearer ${cfg.adminToken}` },
});
if (res.status === 404) { console.error("No phone enrolled yet. Enable alerts in the Tether app first."); process.exit(1); }
if (res.status === 401) { console.error("Worker rejected the admin token. Re-run setup-secrets with --force."); process.exit(1); }
if (!res.ok) { console.error(`Could not fetch the subscription (HTTP ${res.status}).`); process.exit(1); }
const { subscription } = await res.json();
const host = new URL(subscription.endpoint).host;

setVapidDetails(cfg.subject, cfg.vapidPublicKey, cfg.vapidPrivateKey);

const sentAt = new Date().toISOString();
const payload = JSON.stringify({
  title: `Tether test ${label}`,
  body: "Quiet test alert",
  id: `tether-test-${label}-${Date.now()}`,
  sentAt,
});

let status;
let note = "";
try {
  const r = await sendNotification(subscription, payload, { TTL: 60, urgency: "high" });
  status = r.statusCode;
  note = "accepted by push service (not proof of delivery)";
} catch (e) {
  status = e.statusCode ?? "error";
  if (status === 404 || status === 410) note = "subscription expired or removed: tap Enable alerts on the phone again";
  else if (status === 403) note = "push service rejected the VAPID signature: keys may not match the ones used to subscribe";
  else if (status === 400) note = "push service rejected the request format";
  else if (status === 429) note = "rate limited: wait a minute";
  else note = (e.message || String(e)).split("\n")[0];
}

console.log(`${sentAt}  trial ${label}  ${host}  HTTP ${status}  ${note}`);
appendFileSync("trials.local.csv", `${sentAt},${label},${host},${status}\n`);
process.exit(typeof status === "number" && status >= 200 && status < 300 ? 0 : 1);
