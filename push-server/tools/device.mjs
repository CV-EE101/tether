// Tether relay: manage the pair of devices. Run from push-server.
//   node tools/device.mjs create A --partner A   make (or reset) device A; prints one-time codes
//   node tools/device.mjs import-web A           reuse the web app already enrolled at checkpoint 02
//   node tools/device.mjs list                   show both devices (no secrets)
//   node tools/device.mjs revoke A               cut a device off (app token and web subscription)
// One-time codes last 30 minutes. Type them on the phone; never paste them into a chat.
import { readFileSync } from "node:fs";

const cfg = JSON.parse(readFileSync("secrets.local.json", "utf8"));
const [cmd, id, ...rest] = process.argv.slice(2);

async function call(method, path, body) {
  const res = await fetch(cfg.workerUrl + path, {
    method,
    headers: { authorization: `Bearer ${cfg.adminToken}`, "content-type": "application/json" },
    body: body ? JSON.stringify(body) : undefined,
  });
  const data = await res.json().catch(() => ({}));
  if (!res.ok) { console.error(`HTTP ${res.status}: ${data.error || "error"}`); process.exit(1); }
  return data;
}

if (cmd === "create" && /^[AB]$/.test(id || "")) {
  const i = rest.indexOf("--partner");
  const partner = i >= 0 ? rest[i + 1] : (id === "A" ? "B" : "A");
  const r = await call("POST", "/api/admin/devices", { id, partner });
  const until = new Date(r.expiresAt).toLocaleTimeString();
  console.log(`Device ${r.id} -> sends to ${r.partner}. Codes valid until ${until}:`);
  console.log(`\n    Companion app code:  ${r.appCode}`);
  console.log(`    Web app code:        ${r.webCode}   (not needed if you run import-web ${id})\n`);
} else if (cmd === "import-web" && /^[AB]$/.test(id || "")) {
  await call("POST", `/api/admin/devices/${id}/import-legacy`);
  console.log(`Device ${id} now uses the web app subscription enrolled earlier.`);
} else if (cmd === "revoke" && /^[AB]$/.test(id || "")) {
  await call("POST", `/api/admin/devices/${id}/revoke`);
  console.log(`Device ${id} revoked.`);
} else if (cmd === "list") {
  const r = await call("GET", "/api/admin/devices");
  if (r.devices.length === 0) console.log("No devices yet.");
  for (const d of r.devices) {
    console.log(`${d.id} -> ${d.partner_id}   app: ${d.has_app ? "yes" : "no"}   web alerts: ${d.has_web ? "yes" : "no"}${d.revoked ? "   REVOKED" : ""}`);
  }
} else {
  console.log("Usage: node tools/device.mjs create A [--partner A|B] | import-web A | list | revoke A");
}
