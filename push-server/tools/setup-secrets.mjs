// Tether checkpoint 02: one-time secret setup. Run from the project folder:
//   node tools/setup-secrets.mjs https://tether-test.<your-subdomain>.workers.dev
// Creates secrets.local.json (stays on this PC), uploads the three Worker
// secrets with wrangler, deletes the temporary upload file, and prints the
// enrollment code to type on the iPhone. Never paste these values into a chat.

import { generateVAPIDKeys } from "web-push";
import { randomInt, randomBytes } from "node:crypto";
import { existsSync, writeFileSync, unlinkSync } from "node:fs";
import { spawnSync } from "node:child_process";

const LOCAL = "secrets.local.json";
const TEMP = "worker-secrets.tmp.json";

const workerUrl = (process.argv[2] || "").replace(/\/+$/, "");
if (!/^https:\/\/[a-z0-9.-]+\.workers\.dev$/i.test(workerUrl)) {
  console.error("Usage: node tools/setup-secrets.mjs https://tether-test.<your-subdomain>.workers.dev");
  process.exit(1);
}
if (existsSync(LOCAL) && !process.argv.includes("--force")) {
  console.error(`${LOCAL} already exists. Re-running would replace the keys and the phone would need to enroll again.`);
  console.error("If that is what you want, run the same command with --force at the end.");
  process.exit(1);
}

const ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
const enrollCode = Array.from({ length: 10 }, () => ALPHABET[randomInt(ALPHABET.length)]).join("");
const adminToken = randomBytes(32).toString("base64url");
const vapid = generateVAPIDKeys();

const local = {
  workerUrl,
  subject: workerUrl,
  enrollCode,
  adminToken,
  vapidPublicKey: vapid.publicKey,
  vapidPrivateKey: vapid.privateKey,
  createdAt: new Date().toISOString(),
};
writeFileSync(LOCAL, JSON.stringify(local, null, 2));
console.log(`Saved ${LOCAL} on this PC.`);

writeFileSync(TEMP, JSON.stringify({
  ENROLL_CODE: enrollCode,
  ADMIN_TOKEN: adminToken,
  VAPID_PUBLIC_KEY: vapid.publicKey,
}));

let ok = false;
try {
  console.log("Uploading Worker secrets with wrangler...");
  const r = spawnSync(`npx wrangler secret bulk ${TEMP}`, { stdio: "inherit", shell: true });
  ok = r.status === 0;
} finally {
  try { unlinkSync(TEMP); } catch {}
}

if (!ok) {
  console.error("\nSecret upload failed. Fix the error above, then run this again with --force.");
  process.exit(1);
}

console.log("\nDone. Enrollment code for the iPhone (type it in the Tether app; do not share it):");
console.log(`\n    ${enrollCode}\n`);
