// Tether: list the companion app's press-test log from the Worker.
//   node tools/presses.mjs
import { readFileSync } from "node:fs";

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
const res = await fetch(`${cfg.workerUrl}/api/press-test`, {
  headers: { authorization: `Bearer ${cfg.adminToken}` },
});
if (!res.ok) { console.error(`HTTP ${res.status}`); process.exit(1); }
const { presses } = await res.json();
if (presses.length === 0) { console.log("No presses logged yet."); process.exit(0); }
for (const p of presses) {
  const lag = p.appReceivedAt ? ((Date.parse(p.serverAt) - Date.parse(p.appReceivedAt)) / 1000).toFixed(1) : "?";
  console.log(`seq ${String(p.seq).padStart(3)}  app ${p.appReceivedAt}  (${p.appState})  server ${p.serverAt}  app->server ${lag}s`);
}
