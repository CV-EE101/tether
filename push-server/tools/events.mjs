// Tether relay: list the last 30 events with outcome and timing. Run from push-server.
//   node tools/events.mjs
import { readFileSync } from "node:fs";

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
const res = await fetch(`${cfg.workerUrl}/api/admin/events`, { headers: { authorization: `Bearer ${cfg.adminToken}` } });
if (!res.ok) { console.error(`HTTP ${res.status}`); process.exit(1); }
const { events } = await res.json();
if (events.length === 0) { console.log("No events yet."); process.exit(0); }
for (const e of events.reverse()) {
  const t = new Date(e.created_at).toLocaleTimeString();
  const took = e.result_at ? `${((e.result_at - e.created_at) / 1000).toFixed(1)} s` : "-";
  const status = e.status === "pending" && Date.now() > e.expires_at ? "unconfirmed" : e.status;
  console.log(`${t}  ${e.id}  ${e.sender}->${e.recipient}  push ${e.push_status}  ${status.padEnd(11)}  press->receipt ${took}`);
}
