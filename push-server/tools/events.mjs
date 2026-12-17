// Tether relay: list recent events with outcome and timing. Run from push-server.
//   node tools/events.mjs              last 30 events
//   node tools/events.mjs --summary    plus the section 09 numbers for those events
//   node tools/events.mjs --last 100   how many recent events to include (up to 200)
import { readFileSync } from "node:fs";

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
const i = process.argv.indexOf("--last");
const last = i >= 0 ? Number(process.argv[i + 1]) || 30 : 30;
const res = await fetch(`${cfg.workerUrl}/api/admin/events?limit=${last}`, { headers: { authorization: `Bearer ${cfg.adminToken}` } });
if (!res.ok) { console.error(`HTTP ${res.status}`); process.exit(1); }
const { events } = await res.json();
if (events.length === 0) { console.log("No events yet."); process.exit(0); }

const now = Date.now();
const outcome = (e) => (e.status === "pending" && now > e.expires_at ? "unconfirmed" : e.status);
for (const e of [...events].reverse()) {
  const t = new Date(e.created_at).toLocaleTimeString();
  const took = e.result_at ? `${((e.result_at - e.created_at) / 1000).toFixed(1)} s` : "-";
  console.log(`${t}  ${e.id}  ${e.sender}->${e.recipient}  push ${e.push_status}  ${outcome(e).padEnd(11)}  press->receipt ${took}`);
}

if (process.argv.includes("--summary")) {
  const counted = events.filter((e) => outcome(e) !== "muted" && outcome(e) !== "pending");
  const done = counted.filter((e) => e.status === "completed").map((e) => (e.result_at - e.created_at) / 1000).sort((a, b) => a - b);
  const pct = (p) => (done.length ? done[Math.min(done.length - 1, Math.ceil(p * done.length) - 1)].toFixed(1) : "-");
  const within10 = done.filter((s) => s <= 10).length;
  const by = {};
  for (const e of counted) by[outcome(e)] = (by[outcome(e)] || 0) + 1;
  console.log(`\nSummary of the ${events.length} events above (muted ones left out of the rate):`);
  console.log(`  delivered within 10 s: ${within10} of ${counted.length}   (goal: 99 of 100)`);
  console.log(`  median ${pct(0.5)} s, 95th percentile ${pct(0.95)} s   (goal: median under 3 s)`);
  console.log(`  outcomes: ${Object.entries(by).map(([k, v]) => `${k} ${v}`).join(", ")}`);
  console.log("  Times run from the server receiving the press to the receipt; press->server adds about 0.1-0.3 s.");
}
