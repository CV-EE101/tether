// Tether checkpoint 02: Home Screen web app.
// Shows install, permission, service worker, subscription and enrollment state
// separately, and enrolls this phone's push subscription with the Worker.

const $ = (id) => document.getElementById(id);
let vapidPublicKey = null;

function set(id, text, cls) {
  const el = $(id);
  el.textContent = text;
  el.className = cls;
}

function msg(text, cls = "") {
  $("msg").textContent = text;
  $("msg").className = cls;
}

function isStandalone() {
  return window.matchMedia("(display-mode: standalone)").matches || window.navigator.standalone === true;
}

function urlB64ToUint8Array(b64) {
  const pad = "=".repeat((4 - (b64.length % 4)) % 4);
  const raw = atob((b64 + pad).replace(/-/g, "+").replace(/_/g, "/"));
  return Uint8Array.from(raw, (c) => c.charCodeAt(0));
}

async function loadConfig() {
  try {
    const r = await fetch("/api/config", { cache: "no-store" });
    const j = await r.json();
    vapidPublicKey = j.vapidPublicKey;
  } catch {
    vapidPublicKey = null;
  }
}

async function refresh() {
  set("s-standalone", isStandalone() ? "Yes" : "No: open from the icon", isStandalone() ? "ok" : "bad");

  if (!("Notification" in window)) {
    set("s-permission", "Unavailable here", "bad");
  } else {
    const p = Notification.permission;
    set("s-permission", p === "granted" ? "Allowed" : p === "denied" ? "Denied" : "Not asked yet", p === "granted" ? "ok" : p === "denied" ? "bad" : "wait");
  }

  let reg = null;
  if (!("serviceWorker" in navigator)) {
    set("s-sw", "Unsupported", "bad");
  } else {
    reg = await navigator.serviceWorker.getRegistration();
    set("s-sw", reg && reg.active ? "Active" : reg ? "Installing" : "Not registered", reg && reg.active ? "ok" : "wait");
  }

  if (!reg || !("pushManager" in reg)) {
    set("s-sub", "Unavailable", "bad");
  } else {
    const sub = await reg.pushManager.getSubscription();
    set("s-sub", sub ? "Active" : "None", sub ? "ok" : "wait");
  }

  let enrolledAt = null;
  try { enrolledAt = localStorage.getItem("tetherEnrolledAt"); } catch {}
  set("s-enrolled", enrolledAt ? "Yes" : "No", enrolledAt ? "ok" : "wait");

  if (!vapidPublicKey) msg("Server key not set yet. Finish the PC setup, then tap Refresh.", "bad");
}

async function enable() {
  msg("");
  const code = $("code").value.trim().toUpperCase();
  if (!code) { msg("Type the enrollment code first.", "bad"); return; }
  if (!isStandalone()) { msg("Open Tether from its Home Screen icon, not from Safari.", "bad"); return; }
  if (!("Notification" in window)) { msg("Notifications are unavailable here.", "bad"); return; }

  // Ask first, directly inside the tap, so iOS treats it as a user gesture.
  const permission = await Notification.requestPermission();
  if (permission !== "granted") { await refresh(); msg("Permission was not granted. Check Settings > Notifications > Tether.", "bad"); return; }

  try {
    if (!vapidPublicKey) await loadConfig();
    if (!vapidPublicKey) throw new Error("Server key missing. Finish the PC setup first.");
    const reg = await navigator.serviceWorker.ready;
    let sub = await reg.pushManager.getSubscription();
    if (!sub) {
      sub = await reg.pushManager.subscribe({
        userVisibleOnly: true,
        applicationServerKey: urlB64ToUint8Array(vapidPublicKey),
      });
    }
    const r = await fetch("/api/enroll", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ code, subscription: sub.toJSON() }),
    });
    const j = await r.json().catch(() => ({}));
    if (!r.ok) throw new Error(j.error === "wrong_code" ? "Wrong enrollment code." : "Enrollment failed (" + r.status + ").");
    try { localStorage.setItem("tetherEnrolledAt", j.enrolledAt || new Date().toISOString()); } catch {}
    $("code").value = "";
    msg("Enrolled. You can close the app and send a test from the PC.", "ok");
  } catch (e) {
    msg(e.message || String(e), "bad");
  }
  await refresh();
}

$("enable").addEventListener("click", enable);
$("refresh").addEventListener("click", async () => { msg(""); await loadConfig(); await refresh(); });

(async () => {
  if ("serviceWorker" in navigator) {
    try { await navigator.serviceWorker.register("/sw.js", { scope: "/" }); } catch (e) { msg("Service worker failed: " + e.message, "bad"); }
  }
  await loadConfig();
  await refresh();
  if (navigator.serviceWorker) navigator.serviceWorker.ready.then(refresh);
})();
