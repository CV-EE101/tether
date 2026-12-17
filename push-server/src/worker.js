// Tether relay Worker (Phase 1).
//
// Serves the Home Screen web app (./public) and the relay API described in the
// handoff, section 07. One private pair of devices (A and B), each with:
//   - a companion-app device token (only its SHA-256 is stored), and
//   - a Home Screen web app push subscription.
//
// Device API (Authorization: Bearer <device token>):
//   POST /api/events        {id, pattern}       sender's app submits a press; server picks the partner
//   GET  /api/pending                            recipient's app fetches live events, oldest first
//   POST /api/receipts      {id, result}         recipient's app reports completed/muted/failed/expired
//   GET  /api/status/:id                         sender's app checks the outcome
// Enrollment (one-time codes created by the PC admin tool):
//   POST /api/redeem        {code}               companion app swaps an app code for its device token
//   POST /api/enroll        {code, subscription} web app binds its push subscription (web code)
// Admin (Authorization: Bearer <ADMIN_TOKEN>): /api/admin/...
// Legacy checkpoint-02 tools: /api/config, ENROLL_CODE enrollment, /api/subscription.
//
// Secrets: ADMIN_TOKEN, ENROLL_CODE, VAPID_PUBLIC_KEY, VAPID_PRIVATE_KEY.
// The alert carries no event ID, pattern or token: the app fetches those with its own credentials.

import { buildPushPayload } from "@block65/webcrypto-web-push";

const LEGACY_SUB_KEY = "subscription:A";
const EVENT_LIFETIME_MS = 30_000;
const CODE_LIFETIME_MS = 30 * 60_000;
const MAX_EVENTS_PER_MINUTE = 20;
const RESULTS = new Set(["completed", "muted", "failed", "expired", "duplicate"]);
const DEVICE_IDS = new Set(["A", "B"]);

/* ---------- helpers ---------- */

function json(body, status = 200) {
  return new Response(JSON.stringify(body), {
    status,
    headers: { "content-type": "application/json", "cache-control": "no-store" },
  });
}

function safeEqual(a, b) {
  if (typeof a !== "string" || typeof b !== "string") return false;
  const enc = new TextEncoder();
  const x = enc.encode(a);
  const y = enc.encode(b);
  if (x.byteLength !== y.byteLength) return false;
  return crypto.subtle.timingSafeEqual(x, y);
}

function bearer(request) {
  const auth = request.headers.get("authorization") || "";
  return auth.startsWith("Bearer ") ? auth.slice(7).trim() : "";
}

function isAdmin(request, env) {
  return Boolean(env.ADMIN_TOKEN) && safeEqual(bearer(request), env.ADMIN_TOKEN);
}

async function sha256hex(text) {
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text));
  return [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

function randomToken(bytes = 32) {
  const a = crypto.getRandomValues(new Uint8Array(bytes));
  return btoa(String.fromCharCode(...a)).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}

function randomCode(length = 10) {
  const alphabet = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"; // 31 symbols, no look-alikes
  let out = "";
  while (out.length < length) {
    for (const x of crypto.getRandomValues(new Uint8Array(16))) {
      if (x < 248 && out.length < length) out += alphabet[x % 31]; // 248 = 8 * 31: no bias
    }
  }
  return out;
}

function validSubscription(sub) {
  if (!sub || typeof sub !== "object") return false;
  if (typeof sub.endpoint !== "string" || !sub.endpoint.startsWith("https://")) return false;
  if (sub.endpoint.length > 2048) return false;
  const k = sub.keys || {};
  return typeof k.p256dh === "string" && typeof k.auth === "string"
    && k.p256dh.length < 200 && k.auth.length < 100;
}

function cleanSubscription(sub) {
  return { endpoint: sub.endpoint, keys: { p256dh: sub.keys.p256dh, auth: sub.keys.auth } };
}

async function readJson(request) {
  try { return await request.json(); } catch { return null; }
}

async function authDevice(request, env) {
  const token = bearer(request);
  if (token.length < 20) return null;
  const hash = await sha256hex(token);
  return env.DB.prepare(
    "SELECT id, partner_id, push_sub FROM devices WHERE token_hash = ? AND revoked = 0",
  ).bind(hash).first();
}

/* ---------- Web Push ---------- */

async function sendQuietAlert(env, origin, recipient, ttlSeconds) {
  if (!recipient || !recipient.push_sub) return 0;
  if (!env.VAPID_PRIVATE_KEY || !env.VAPID_PUBLIC_KEY) return -1;
  const subscription = { ...JSON.parse(recipient.push_sub), expirationTime: null };
  const message = {
    // Generic on purpose: the alert only says "check for work". Random tag so alerts never merge.
    data: JSON.stringify({ title: "Tether", body: "Heartbeat", id: "tether-" + randomToken(6) }),
    options: { ttl: Math.max(1, ttlSeconds), urgency: "high" },
  };
  const vapid = { subject: origin, publicKey: env.VAPID_PUBLIC_KEY, privateKey: env.VAPID_PRIVATE_KEY };
  try {
    const payload = await buildPushPayload(message, subscription, vapid);
    const res = await fetch(subscription.endpoint, payload);
    if (res.status === 404 || res.status === 410) {
      // The subscription is gone; forget it so the web app can enroll again.
      await env.DB.prepare("UPDATE devices SET push_sub = NULL WHERE id = ?").bind(recipient.id).run();
    }
    return res.status;
  } catch {
    return -2;
  }
}

/* ---------- device API ---------- */

async function postEvent(request, env, device, origin) {
  const body = await readJson(request);
  if (!body) return json({ error: "bad_json" }, 400);
  const id = typeof body.id === "string" ? body.id.toLowerCase() : "";
  const pattern = Number.isInteger(body.pattern) ? body.pattern : 1;
  if (!/^[0-9a-f]{16}$/.test(id)) return json({ error: "bad_id" }, 400);
  if (pattern < 1 || pattern > 4) return json({ error: "bad_pattern" }, 400);
  if (!device.partner_id) return json({ error: "no_partner" }, 409);

  const existing = await env.DB.prepare("SELECT sender, status FROM events WHERE id = ?").bind(id).first();
  if (existing) {
    // Retries reuse the same ID and are accepted once.
    if (existing.sender !== device.id) return json({ error: "id_in_use" }, 409);
    return json({ accepted: true, duplicate: true, status: existing.status });
  }

  const now = Date.now();
  const recent = await env.DB.prepare(
    "SELECT COUNT(*) AS n FROM events WHERE sender = ? AND created_at > ?",
  ).bind(device.id, now - 60_000).first();
  if (recent && recent.n >= MAX_EVENTS_PER_MINUTE) return json({ error: "rate_limited" }, 429);

  await env.DB.prepare(
    "INSERT INTO events (id, sender, recipient, pattern, test, created_at, expires_at, status, push_status) " +
    "VALUES (?, ?, ?, ?, 1, ?, ?, 'pending', 0)",
  ).bind(id, device.id, device.partner_id, pattern, now, now + EVENT_LIFETIME_MS).run();

  const recipient = await env.DB.prepare(
    "SELECT id, push_sub FROM devices WHERE id = ? AND revoked = 0",
  ).bind(device.partner_id).first();
  const pushStatus = await sendQuietAlert(env, origin, recipient, Math.floor(EVENT_LIFETIME_MS / 1000));
  await env.DB.prepare("UPDATE events SET push_status = ? WHERE id = ?").bind(pushStatus, id).run();

  return json({ accepted: true, serverAt: now, expiresAt: now + EVENT_LIFETIME_MS, pushStatus });
}

async function getPending(env, device) {
  const now = Date.now();
  const { results } = await env.DB.prepare(
    "SELECT id, pattern, expires_at FROM events WHERE recipient = ? AND status = 'pending' AND expires_at > ? " +
    "ORDER BY created_at LIMIT 10",
  ).bind(device.id, now).all();
  return json({
    serverAt: now,
    events: results.map((e) => ({ id: e.id, pattern: e.pattern, remainingMs: e.expires_at - now })),
  });
}

async function postReceipt(request, env, device) {
  const body = await readJson(request);
  if (!body) return json({ error: "bad_json" }, 400);
  const id = typeof body.id === "string" ? body.id.toLowerCase() : "";
  const result = typeof body.result === "string" ? body.result : "";
  if (!/^[0-9a-f]{16}$/.test(id) || !RESULTS.has(result)) return json({ error: "bad_receipt" }, 400);

  const event = await env.DB.prepare("SELECT recipient, status FROM events WHERE id = ?").bind(id).first();
  if (!event) return json({ error: "not_found" }, 404);
  if (event.recipient !== device.id) return json({ error: "not_recipient" }, 403);

  // A duplicate report means the board already handled this ID: never a new outcome.
  if (result === "duplicate" || event.status !== "pending") {
    return json({ status: event.status, ignored: true });
  }
  await env.DB.prepare(
    "UPDATE events SET status = ?, result_at = ? WHERE id = ? AND status = 'pending'",
  ).bind(result, Date.now(), id).run();
  return json({ status: result });
}

async function getStatus(env, device, id) {
  if (!/^[0-9a-f]{16}$/.test(id)) return json({ error: "bad_id" }, 400);
  const e = await env.DB.prepare(
    "SELECT sender, status, created_at, expires_at, result_at, push_status FROM events WHERE id = ?",
  ).bind(id).first();
  if (!e) return json({ error: "not_found" }, 404);
  if (e.sender !== device.id) return json({ error: "not_sender" }, 403);
  // After expiry with no receipt the outcome is unknown, which is different from a known failure.
  const status = e.status === "pending" && Date.now() > e.expires_at ? "unconfirmed" : e.status;
  return json({ status, createdAt: e.created_at, resultAt: e.result_at, pushStatus: e.push_status });
}

/* ---------- enrollment ---------- */

async function takeCode(env, code, kind) {
  const hash = await sha256hex(code);
  const row = await env.DB.prepare(
    "SELECT device_id FROM codes WHERE code_hash = ? AND kind = ? AND used = 0 AND expires_at > ?",
  ).bind(hash, kind, Date.now()).first();
  if (!row) return null;
  const done = await env.DB.prepare(
    "UPDATE codes SET used = 1 WHERE code_hash = ? AND used = 0",
  ).bind(hash).run();
  return done.meta && done.meta.changes === 1 ? row.device_id : null;
}

async function redeem(request, env) {
  const body = await readJson(request);
  const code = body && typeof body.code === "string" ? body.code.trim().toUpperCase() : "";
  if (!code) return json({ error: "bad_code" }, 400);
  const deviceId = await takeCode(env, code, "app");
  if (!deviceId) return json({ error: "wrong_or_expired_code" }, 403);
  const token = randomToken(32);
  await env.DB.prepare("UPDATE devices SET token_hash = ? WHERE id = ?").bind(await sha256hex(token), deviceId).run();
  return json({ deviceId, token });
}

async function enrollWeb(request, env) {
  const body = await readJson(request);
  if (!body) return json({ error: "bad_json" }, 400);
  const code = typeof body.code === "string" ? body.code.trim().toUpperCase() : "";
  if (!validSubscription(body.subscription)) return json({ error: "bad_subscription" }, 400);
  const sub = cleanSubscription(body.subscription);
  const enrolledAt = new Date().toISOString();

  const deviceId = code ? await takeCode(env, code, "web") : null;
  if (deviceId) {
    await env.DB.prepare("UPDATE devices SET push_sub = ? WHERE id = ?").bind(JSON.stringify(sub), deviceId).run();
    return json({ ok: true, enrolledAt, deviceId });
  }
  // Legacy checkpoint-02 enrollment for tools/send.mjs.
  if (env.ENROLL_CODE && safeEqual(code, env.ENROLL_CODE)) {
    await env.TETHER_KV.put(LEGACY_SUB_KEY, JSON.stringify({ subscription: sub, enrolledAt }));
    return json({ ok: true, enrolledAt });
  }
  return json({ error: "wrong_code" }, 403);
}

/* ---------- admin ---------- */

async function admin(request, env, path) {
  if (path === "/api/admin/devices" && request.method === "GET") {
    const { results } = await env.DB.prepare(
      "SELECT id, partner_id, token_hash IS NOT NULL AS has_app, push_sub IS NOT NULL AS has_web, revoked FROM devices ORDER BY id",
    ).all();
    return json({ devices: results });
  }

  if (path === "/api/admin/devices" && request.method === "POST") {
    const body = await readJson(request);
    const id = body && body.id;
    const partner = body && body.partner;
    if (!DEVICE_IDS.has(id) || !DEVICE_IDS.has(partner)) return json({ error: "ids must be A or B" }, 400);
    await env.DB.prepare(
      "INSERT INTO devices (id, partner_id, created_at) VALUES (?, ?, ?) " +
      "ON CONFLICT(id) DO UPDATE SET partner_id = excluded.partner_id, revoked = 0",
    ).bind(id, partner, Date.now()).run();
    const appCode = randomCode();
    const webCode = randomCode();
    const expires = Date.now() + CODE_LIFETIME_MS;
    await env.DB.batch([
      env.DB.prepare("DELETE FROM codes WHERE device_id = ?").bind(id),
      env.DB.prepare("INSERT INTO codes (code_hash, device_id, kind, expires_at) VALUES (?, ?, 'app', ?)")
        .bind(await sha256hex(appCode), id, expires),
      env.DB.prepare("INSERT INTO codes (code_hash, device_id, kind, expires_at) VALUES (?, ?, 'web', ?)")
        .bind(await sha256hex(webCode), id, expires),
    ]);
    return json({ id, partner, appCode, webCode, expiresAt: expires });
  }

  const m = path.match(/^\/api\/admin\/devices\/([AB])\/(import-legacy|revoke)$/);
  if (m && request.method === "POST") {
    const id = m[1];
    if (m[2] === "import-legacy") {
      const raw = await env.TETHER_KV.get(LEGACY_SUB_KEY);
      if (!raw) return json({ error: "no legacy subscription" }, 404);
      const sub = cleanSubscription(JSON.parse(raw).subscription);
      const r = await env.DB.prepare("UPDATE devices SET push_sub = ? WHERE id = ?").bind(JSON.stringify(sub), id).run();
      return r.meta.changes === 1 ? json({ ok: true }) : json({ error: "no such device" }, 404);
    }
    await env.DB.batch([
      env.DB.prepare("UPDATE devices SET revoked = 1, token_hash = NULL, push_sub = NULL WHERE id = ?").bind(id),
      env.DB.prepare("DELETE FROM codes WHERE device_id = ?").bind(id),
    ]);
    return json({ ok: true });
  }

  if (path === "/api/admin/events" && request.method === "GET") {
    const asked = parseInt(new URL(request.url).searchParams.get("limit") || "30", 10);
    const limit = Math.min(200, Math.max(1, Number.isFinite(asked) ? asked : 30));
    const { results } = await env.DB.prepare(
      "SELECT id, sender, recipient, pattern, created_at, expires_at, status, result_at, push_status " +
      "FROM events ORDER BY created_at DESC LIMIT ?",
    ).bind(limit).all();
    return json({ events: results });
  }

  return json({ error: "not_found" }, 404);
}

/* ---------- router ---------- */

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const path = url.pathname;

    if (path === "/api/config" && request.method === "GET") {
      return json({ vapidPublicKey: env.VAPID_PUBLIC_KEY || null });
    }
    if (path === "/api/enroll" && request.method === "POST") return enrollWeb(request, env);
    if (path === "/api/redeem" && request.method === "POST") return redeem(request, env);

    if (path.startsWith("/api/admin/")) {
      if (!isAdmin(request, env)) return json({ error: "unauthorized" }, 401);
      return admin(request, env, path);
    }

    if (path === "/api/subscription") {
      if (!isAdmin(request, env)) return json({ error: "unauthorized" }, 401);
      if (request.method === "GET") {
        const raw = await env.TETHER_KV.get(LEGACY_SUB_KEY);
        if (!raw) return json({ error: "not_enrolled" }, 404);
        return new Response(raw, { headers: { "content-type": "application/json", "cache-control": "no-store" } });
      }
      if (request.method === "DELETE") {
        await env.TETHER_KV.delete(LEGACY_SUB_KEY);
        return json({ ok: true });
      }
    }

    if (path === "/api/events" || path === "/api/pending" || path === "/api/receipts" || path.startsWith("/api/status/")) {
      const device = await authDevice(request, env);
      if (!device) return json({ error: "unauthorized" }, 401);
      if (path === "/api/events" && request.method === "POST") return postEvent(request, env, device, url.origin);
      if (path === "/api/pending" && request.method === "GET") return getPending(env, device);
      if (path === "/api/receipts" && request.method === "POST") return postReceipt(request, env, device);
      if (path.startsWith("/api/status/") && request.method === "GET") {
        return getStatus(env, device, path.slice("/api/status/".length).toLowerCase());
      }
    }

    if (path.startsWith("/api/")) return json({ error: "not_found" }, 404);
    return env.ASSETS.fetch(request);
  },
};
