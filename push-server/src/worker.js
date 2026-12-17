// Tether Phase 1, checkpoint 02 Worker.
// Serves the Home Screen web app (from ./public) and a tiny API:
//   GET    /api/config        public VAPID key for the phone
//   POST   /api/enroll        phone saves its push subscription (needs ENROLL_CODE)
//   GET    /api/subscription  PC sender fetches it (needs ADMIN_TOKEN)
//   DELETE /api/subscription  retire the test subscription (needs ADMIN_TOKEN)
//   POST   /api/press-test    companion app logs a board press (needs APP_TOKEN)
//   GET    /api/press-test    PC reads the last 50 press logs (needs ADMIN_TOKEN)
// Secrets: ENROLL_CODE, ADMIN_TOKEN, VAPID_PUBLIC_KEY (setup-secrets), APP_TOKEN (setup-app-token).
// The VAPID private key never leaves the PC.

const SUB_KEY = "subscription:A";
const PRESS_KEY = "press-test:A";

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

function isAdmin(request, env) {
  const auth = request.headers.get("authorization") || "";
  const token = auth.startsWith("Bearer ") ? auth.slice(7) : "";
  return Boolean(env.ADMIN_TOKEN) && safeEqual(token, env.ADMIN_TOKEN);
}

function validSubscription(sub) {
  if (!sub || typeof sub !== "object") return false;
  if (typeof sub.endpoint !== "string" || !sub.endpoint.startsWith("https://")) return false;
  if (sub.endpoint.length > 2048) return false;
  const k = sub.keys || {};
  return typeof k.p256dh === "string" && typeof k.auth === "string"
    && k.p256dh.length < 200 && k.auth.length < 100;
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const path = url.pathname;

    if (path === "/api/config" && request.method === "GET") {
      return json({ vapidPublicKey: env.VAPID_PUBLIC_KEY || null });
    }

    if (path === "/api/enroll" && request.method === "POST") {
      let body;
      try { body = await request.json(); } catch { return json({ error: "bad_json" }, 400); }
      const code = typeof body.code === "string" ? body.code.trim().toUpperCase() : "";
      if (!env.ENROLL_CODE || !safeEqual(code, env.ENROLL_CODE)) {
        return json({ error: "wrong_code" }, 403);
      }
      if (!validSubscription(body.subscription)) return json({ error: "bad_subscription" }, 400);
      const record = {
        subscription: {
          endpoint: body.subscription.endpoint,
          keys: { p256dh: body.subscription.keys.p256dh, auth: body.subscription.keys.auth },
        },
        enrolledAt: new Date().toISOString(),
      };
      await env.TETHER_KV.put(SUB_KEY, JSON.stringify(record));
      return json({ ok: true, enrolledAt: record.enrolledAt });
    }

    if (path === "/api/subscription") {
      if (!isAdmin(request, env)) return json({ error: "unauthorized" }, 401);
      if (request.method === "GET") {
        const raw = await env.TETHER_KV.get(SUB_KEY);
        if (!raw) return json({ error: "not_enrolled" }, 404);
        return new Response(raw, { headers: { "content-type": "application/json", "cache-control": "no-store" } });
      }
      if (request.method === "DELETE") {
        await env.TETHER_KV.delete(SUB_KEY);
        return json({ ok: true });
      }
    }

    // Companion-app test log: the app POSTs here when the board wakes it.
    if (path === "/api/press-test") {
      if (request.method === "POST") {
        const auth = request.headers.get("authorization") || "";
        const token = auth.startsWith("Bearer ") ? auth.slice(7) : "";
        if (!env.APP_TOKEN || !safeEqual(token, env.APP_TOKEN)) return json({ error: "unauthorized" }, 401);
        let body;
        try { body = await request.json(); } catch { return json({ error: "bad_json" }, 400); }
        const entry = {
          seq: Number.isInteger(body.seq) ? body.seq : null,
          boardUptimeMs: Number.isInteger(body.boardUptimeMs) ? body.boardUptimeMs : null,
          appReceivedAt: typeof body.appReceivedAt === "string" ? body.appReceivedAt.slice(0, 40) : null,
          appState: typeof body.appState === "string" ? body.appState.slice(0, 20) : null,
          serverAt: new Date().toISOString(),
        };
        const raw = await env.TETHER_KV.get(PRESS_KEY);
        const list = raw ? JSON.parse(raw) : [];
        list.push(entry);
        await env.TETHER_KV.put(PRESS_KEY, JSON.stringify(list.slice(-50)));
        return json({ ok: true, serverAt: entry.serverAt });
      }
      if (request.method === "GET") {
        if (!isAdmin(request, env)) return json({ error: "unauthorized" }, 401);
        const raw = await env.TETHER_KV.get(PRESS_KEY);
        return json({ presses: raw ? JSON.parse(raw) : [] });
      }
    }

    if (path.startsWith("/api/")) return json({ error: "not_found" }, 404);

    return env.ASSETS.fetch(request);
  },
};
