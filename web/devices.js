'use strict';
const el = id => document.getElementById(id);
const valid = dns => typeof dns === 'string' && /^(?:[a-z0-9-]+\.)+[a-z0-9-]+$/i.test(dns);
const url = dns => 'https://' + dns + ':7443';
const shortName = dns => dns.split('.')[0];
let host = '', devices = [], filter = 'all', busy = false, timer;
function node(parent, tag, text, cls = '') {
  const item = document.createElement(tag);
  item.textContent = text;
  item.className = cls;
  parent.append(item);
  return item;
}
function link(parent, text, href, cls) {
  const a = node(parent, 'a', text, cls);
  a.href = href;
  a.target = '_blank';
  a.rel = 'noopener noreferrer';
}
async function wake(device, button) {
  button.disabled = true;
  try {
    const res = await fetch('/api/devices/wake', {
      method: 'POST', headers: {'Content-Type':'application/json;charset=UTF-8'},
      body: JSON.stringify({dns:device.dns}),
    });
    if (!res.ok) throw new Error();
    el('notice').textContent = '已向 ' + shortName(device.dns) + ' 发送唤醒请求，请稍候。';
    clearTimeout(timer);
    timer = setTimeout(refresh, 10000);
  } catch {
    el('notice').textContent = '唤醒请求失败，请检查设备是否支持网络唤醒。';
  } finally { button.disabled = false; }
}
function render() {
  const query = el('search').value.trim().toLowerCase();
  const list = el('list');
  list.replaceChildren();
  for (const d of devices) {
    if (!d.dns.toLowerCase().includes(query) || (filter !== 'all' && d.online !== (filter === 'up'))) continue;
    const row = node(list, 'article', '', d.online ? '' : 'off');
    node(row, 'span', '', 'icon').setAttribute('aria-hidden','true');
    const info = node(row, 'div', '', 'info');
    const title = node(info, 'h2', shortName(d.dns));
    title.title = d.dns;
    if (d.dns === host) node(title,'small','入口电脑');
    if (d.here) node(title,'small','当前设备');
    const state = node(info,'div','','state');
    node(state,'b',d.online ? '在线' : '离线');
    const details = [];
    if (d.online && d.path) details.push(d.path === 'direct' ? '直连' : '中继');
    if (d.online && d.ms) details.push(d.ms + ' ms');
    const last = Date.parse(d.lastSeen);
    if (!d.online && last > 0) details.push('上次在线 ' + new Date(last).toLocaleString('zh-CN', {hour12:false}));
    state.append(details.join(' · '));
    const actions = node(row,'div','','actions');
    if (d.online && !d.here) {
      link(actions,'文件传输',url(d.dns) + '/files');
      link(actions,'远程控制',url(d.dns) + '/','primary');
    } else if (!d.online && d.wake) {
      const button = node(actions,'button','远程唤醒');
      button.onclick = () => wake(d,button);
    }
    if (!actions.children.length) actions.remove();
  }
  el('empty').hidden = !!list.children.length;
  el('empty').textContent = host ? '没有符合条件的设备' : '入口电脑尚未连接 Tailscale，请检查网络后刷新。';
}
async function refresh() {
  if (busy) return;
  clearTimeout(timer);
  busy = true;
  el('refresh').disabled = true;
  el('refresh').textContent = '刷新中…';
  let delay = 20000;
  try {
    const res = await fetch('/api/devices', {method:'POST', cache:'no-store', signal:AbortSignal.timeout(30000)});
    if (res.status === 429) { delay = 1800; return; }
    if (res.status === 403) throw new Error('请使用同一 Tailscale 网络中有访问权限的设备打开主列表。');
    if (!res.ok) throw new Error();
    const data = await res.json();
    host = valid(data.host) ? data.host : '';
    devices = data.devices.filter(d => valid(d.dns) && host && d.dns.slice(d.dns.indexOf('.')) === host.slice(host.indexOf('.')));
    devices.sort((a,b) => Number(b.online)-Number(a.online) || Number(a.here)-Number(b.here) || a.dns.localeCompare(b.dns));
    el('copy').hidden = !host;
    el('network').textContent = host ? 'Tailscale  /  ' + shortName(host) : 'Tailscale 未连接';
    el('summary').textContent = devices.filter(d=>d.online).length + ' 台在线 · 共 ' + devices.length + ' 台';
    el('hint').textContent = host ? '延迟和连接方式以入口电脑 ' + shortName(host) + ' 为准。' : '';
    el('notice').textContent = '';
    el('updated').textContent = '更新于 ' + new Date().toLocaleTimeString('zh-CN',{hour12:false}) + ' · 每 20 秒刷新';
    render();
  } catch (error) {
    host = ''; devices = [];
    el('copy').hidden = true;
    for (const id of ['summary','updated','hint','notice']) el(id).textContent = '';
    el('network').textContent = 'Tailscale';
    render();
    el('empty').textContent = error.message.startsWith('请使用') ? error.message : '暂时无法获取设备列表，请检查入口电脑和 Tailscale 连接。';
  } finally {
    el('refresh').disabled = false;
    el('refresh').textContent = '刷新';
    busy = false;
    if (!document.hidden) timer = setTimeout(refresh, delay);
  }
}
el('refresh').onclick = refresh;
el('search').oninput = render;
for (const button of el('filters').children) button.onclick = () => {
  filter = button.dataset.filter;
  for (const b of el('filters').children) b.setAttribute('aria-pressed',String(b === button));
  render();
};
el('copy').onclick = async () => {
  if (!host) return;
  const address = url(host) + '/devices';
  try {
    await navigator.clipboard.writeText(address);
    el('notice').textContent = '已复制主列表链接';
  } catch { el('notice').textContent = address; }
};
document.addEventListener('visibilitychange', () => {
  if (document.hidden) clearTimeout(timer);
  else refresh();
});
refresh();
