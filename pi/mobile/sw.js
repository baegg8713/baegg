self.addEventListener('push', event => {
  const body = event.data ? event.data.text() : '새 전투 알림이 도착했습니다.';
  event.waitUntil(self.registration.showNotification('거상 원격 패널', {body, icon:'/icon-192.png'}));
});
self.addEventListener('notificationclick', event => {
  event.notification.close();
  event.waitUntil((async () => {
    const windows = await self.clients.matchAll({type:'window', includeUncontrolled:true});
    const panel = windows.find(client => new URL(client.url).origin === self.location.origin);
    if (panel) return panel.focus();
    return self.clients.openWindow('/');
  })());
});
