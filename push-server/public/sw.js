// Tether checkpoint 02 service worker.
// Shows exactly one visible notification per push. Each test gets its own tag,
// so a new alert never replaces an earlier one.

self.addEventListener("install", () => self.skipWaiting());
self.addEventListener("activate", (event) => event.waitUntil(self.clients.claim()));

self.addEventListener("push", (event) => {
  let data = {};
  try { data = event.data ? event.data.json() : {}; } catch { data = {}; }
  const title = typeof data.title === "string" ? data.title : "Tether test";
  const options = {
    body: typeof data.body === "string" ? data.body : "Quiet test alert",
    tag: typeof data.id === "string" ? data.id : "tether-" + Date.now(),
    icon: "/icon-192.png",
    data: { id: data.id || null, sentAt: data.sentAt || null },
  };
  event.waitUntil(self.registration.showNotification(title, options));
});

self.addEventListener("notificationclick", (event) => {
  event.notification.close();
  event.waitUntil((async () => {
    const all = await self.clients.matchAll({ type: "window", includeUncontrolled: true });
    for (const c of all) { if ("focus" in c) return c.focus(); }
    return self.clients.openWindow("/");
  })());
});
