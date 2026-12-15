import { api } from './api.js';
import { uploadParts, cancelParts } from './upload-parts.js';

const $ = (id) => document.getElementById(id);
const jobs = [];
const slash = String.fromCharCode(92);
const join = (base, name) => base.endsWith(slash) ? base + name : base + slash + name;
const route = (op, path, name = '') => '/api/files/' + op + '?' + new URLSearchParams({ path, name });
const remoteList = async (path) => (await api(route('list', path), 'POST')).entries;
const pickerAvailable = typeof window.showDirectoryPicker === 'function';
const date = new Intl.DateTimeFormat('zh-CN', {
  month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit', hour12: false,
});
const sortNames = new Intl.Collator('zh-CN', { numeric: true });
function bytes(n) {
  if (!Number.isFinite(n)) return '—';
  const unit = Math.min(4, Math.floor(Math.log2(Math.max(1, n)) / 10));
  return (n / (1024 ** unit)).toFixed(unit ? 1 : 0) + ' ' + ['B','KiB','MiB','GiB','TiB'][unit];
}
function element(tag, text = '') {
  const node = document.createElement(tag);
  node.textContent = text;
  return node;
}
function report(error) {
  if (error.name !== 'AbortError') $('notice').textContent = error.message;
}
function action(node, callback) {
  node.onclick = async () => {
    $('notice').textContent = '';
    try { await callback(); } catch (error) { report(error); }
  };
}
function button(parent, label, callback) {
  const node = element('button', label);
  action(node, callback);
  parent.append(node);
  return node;
}
function cell(row, value) {
  const td = row.insertCell();
  td.textContent = td.title = value;
  return td;
}

async function localList(handle) {
  if (handle.items) return [...handle.items.values()];
  const entries = [];
  for await (const child of handle.values()) {
    const entry = { name: child.name, dir: child.kind === 'directory', handle: child };
    entries.push(entry);
  }
  for (let index = 0; index < entries.length; index += 24) {
    await Promise.all(entries.slice(index, index + 24).map(async (entry) => {
      if (entry.dir) return;
      try {
        const file = await entry.handle.getFile();
        entry.size = file.size;
        entry.modified = file.lastModified;
      } catch { entry.unavailable = true; }
    }));
  }
  return entries;
}

function pickedFiles(files) {
  const root = { name: '已选文件', items: new Map() };
  for (const file of files) {
    const parts = (file.webkitRelativePath || file.name).split('/');
    parts.pop();
    let at = root;
    for (const name of parts) {
      if (!at.items.has(name)) at.items.set(name, { name, dir: true, handle: { name, items: new Map() } });
      at = at.items.get(name).handle;
    }
    at.items.set(file.name, { name: file.name, dir: false, file, size: file.size, modified: file.lastModified });
  }
  return root;
}

function createPane(id, label, title, sendLabel) {
  const node = $(id);
  node.append($('pane').content.cloneNode(true));
  const find = (selector) => node.querySelector(selector);
  find('.badge').textContent = label;
  find('h2').textContent = title;
  find('.send').textContent = sendLabel;
  const pane = {
    find, path: '', stack: [], entries: [], selected: new Set(), revision: 0,
    local: id === 'local', all: find('thead input'), places: find('.places'),
  };
  pane.all.onchange = () => {
    pane.selected = new Set(pane.all.checked ? pane.entries.filter(selectable) : []);
    render(pane);
  };
  action(find('.refresh'), () => navigate(pane));
  action(find('.up'), () => {
    if (pane.local) return navigate(pane, pane.stack.slice(0, -1));
    const at = pane.path.lastIndexOf(slash);
    return navigate(pane, pane.path.length <= 3 ? '' : pane.path.slice(0, at === 2 ? 3 : at));
  });
  action(find('.create'), async () => {
    const name = prompt('新建文件夹名称')?.trim();
    if (!name) return;
    if (pane.local) await pane.stack.at(-1).getDirectoryHandle(name, { create: true });
    else await api(route('mkdir', pane.path, name), 'POST');
    await navigate(pane);
  });
  action(find('.send'), () => enqueue(pane));
  return pane;
}
const local = createPane('local', '主控机', '本机', '发送 →');
const remote = createPane('remote', '被控机', '远端', '← 发送');
const selectable = (entry) => !entry.path && !entry.unavailable;

function updateSelection(pane) {
  const count = pane.selected.size;
  const available = pane.entries.filter(selectable).length;
  pane.all.checked = count > 0 && count === available;
  pane.all.indeterminate = count > 0 && count !== available;
  pane.all.disabled = !available;
  pane.find('footer').textContent = pane.entries.length + ' 项 · 已选 ' + count;
  pane.find('.send').disabled = !count || !remote.path || local.busy || remote.busy;
}

function render(pane) {
  const fragment = document.createDocumentFragment();
  for (const entry of pane.entries) {
    const row = element('tr');
    const check = element('input');
    check.type = 'checkbox';
    check.disabled = !selectable(entry);
    check.checked = pane.selected.has(entry);
    check.setAttribute('aria-label', '选择 ' + entry.name);
    row.classList.toggle('selected', check.checked);
    check.onchange = () => {
      if (check.checked) pane.selected.add(entry);
      else pane.selected.delete(entry);
      row.classList.toggle('selected', check.checked);
      updateSelection(pane);
    };
    row.insertCell().append(check);
    const name = button(row.insertCell(), entry.name, () => {
      if (!entry.dir) return check.click();
      return pane.local ? navigate(pane, [...pane.stack, entry.handle]) :
        navigate(pane, entry.path || join(pane.path, entry.name));
    });
    name.className = entry.dir ? 'name folder' : 'name';
    name.title = entry.path || entry.name;
    cell(row, entry.modified ? date.format(entry.modified) : '—');
    cell(row, entry.dir ? '文件夹' : bytes(entry.size));
    fragment.append(row);
  }
  pane.find('tbody').replaceChildren(fragment);
  pane.find('.empty').textContent = pane.entries.length ? '' :
    (pane.local && !pane.stack.length ? '请选择本机文件夹或文件' : '此文件夹为空');
  pane.find('.path').value = pane.path || (pane.local ? '浏览器默认下载位置' : '此电脑');
  pane.find('.path').title = pane.find('.path').value;
  pane.find('.up').disabled = pane.local ? pane.stack.length < 2 : !pane.path;
  pane.find('.create').disabled = pane.local ? !pane.stack.at(-1)?.getDirectoryHandle : !pane.path;
  updateSelection(pane);
}

async function navigate(pane, target = pane.local ? pane.stack : pane.path) {
  const revision = ++pane.revision;
  pane.busy = true;
  updateSelection(local);
  updateSelection(remote);
  try {
    const entries = pane.local ? (target.length ? await localList(target.at(-1)) : []) : await remoteList(target);
    if (revision !== pane.revision) return;
    pane.entries = entries.sort((a,b) => Number(b.dir) - Number(a.dir) || sortNames.compare(a.name,b.name));
    pane.selected.clear();
    if (pane.local) {
      pane.stack = target;
      pane.path = target.map((h) => h.name).join(slash);
    } else pane.path = target;
    render(pane);
  } finally {
    if (revision === pane.revision) {
      pane.busy = false;
      pane.find('.path').value = pane.path || (pane.local ? '浏览器默认下载位置' : '此电脑');
      updateSelection(local);
      updateSelection(remote);
    }
  }
}

async function chooseLocal() {
  const dir = await window.showDirectoryPicker({ mode: 'readwrite', id: 'tailremote' });
  await navigate(local, [dir]);
}
local.find('.path').readOnly = true;
if (pickerAvailable) button(local.places, '选择本机目录', chooseLocal);
for (const [id, label] of [['pick','选择文件'],['pickTree','选择文件夹']]) {
  const picker = $(id);
  button(local.places, label, () => picker.click());
  picker.onchange = () => {
    if (picker.files.length) navigate(local, [pickedFiles(picker.files)]).catch(report);
    picker.value = '';
  };
}
remote.find('.path').onkeydown = (event) => {
  if (event.key !== 'Enter') return;
  let path = event.target.value.trim().replaceAll('/', slash);
  if (path.length === 2 && path.endsWith(':')) path += slash;
  if (path.length > 3 && path.endsWith(slash)) path = path.slice(0, -1);
  navigate(remote, path === '此电脑' ? '' : path).catch(report);
};
render(local);
render(remote);

async function connect() {
  const device = await api('/api/device');
  const roots = await remoteList('');
  remote.find('h2').textContent = device.name;
  remote.places.replaceChildren();
  button(remote.places, '此电脑', () => navigate(remote, ''));
  for (const entry of roots) button(remote.places, entry.name, () => navigate(remote, entry.path));
  $('status').textContent = '已连接 · ' + device.name;
  $('status').className = 'ready';
  await navigate(remote, roots.find((r) => r.name === '下载')?.path || '');
}
const login = $('login');
login.querySelector('form').onsubmit = async (event) => {
  event.preventDefault();
  const input = login.querySelector('input');
  try {
    await api('/api/auth', 'POST', { token: input.value });
    input.value = '';
    await connect();
    login.close();
  } catch (error) { login.querySelector('p').textContent = error.message; }
};
connect().catch((error) => {
  $('status').textContent = '未连接';
  if (error.status === 401) login.showModal();
  else report(error);
});

function updateProgress(job, current) {
  const now = performance.now();
  if (now - job.sampleAt >= 350) {
    job.speed = Math.max(0, current - job.sampleBytes) * 1000 / (now - job.sampleAt);
    job.sampleAt = now;
    job.sampleBytes = current;
  }
  job.current = current;
  if (!job.paint) job.paint = requestAnimationFrame(() => {
    job.paint = 0;
    if (job.state !== '传输中') return;
    const ratio = job.entry.size ? Math.min(1, job.current / job.entry.size) : 0;
    job.bar.value = ratio;
    job.label.textContent = Math.floor(ratio * 100) + '% · ' + (job.speed ? bytes(job.speed) + '/s' : '传输中');
  });
}
const terminal = (job) => ['已完成','已取消','浏览器保存'].includes(job.state);
function setState(job, state, detail) {
  job.state = state;
  job.label.textContent = job.label.title = detail || state;
  job.bar.hidden = terminal(job);
  job.actions.replaceChildren();
  if (state === '传输中' || state === '等待中') {
    button(job.actions, '暂停', () => stop(job, false));
  } else if (state === '已暂停' || state === '失败') {
    button(job.actions, '继续', () => resume(job));
  }
  if (!terminal(job) && state !== '正在停止') button(job.actions, '取消', () => stop(job, true));
  const pending = jobs.filter((j) => !terminal(j)).length;
  $('summary').textContent = pending ? pending + ' 项未完成' : '';
  $('noTasks').hidden = jobs.length > 0;
  $('pauseAll').disabled = !jobs.some((j) => ['等待中','传输中'].includes(j.state));
  $('resumeAll').disabled = !jobs.some((j) => ['已暂停','失败'].includes(j.state));
  $('clear').disabled = !jobs.some(terminal);
}
function addJob(entry, sending, directory, localPath, handle) {
  const job = { entry, sending, directory, localPath, handle, uploadedBytes: 0, current: 0 };
  job.row = $('tasks').insertRow();
  cell(job.row, entry.name);
  const progress = job.row.insertCell();
  job.label = element('span');
  job.bar = element('progress');
  job.bar.value = 0;
  progress.append(job.label, job.bar);
  cell(job.row, bytes(entry.size));
  cell(job.row, sending ? localPath : directory);
  job.target = cell(job.row, sending ? directory : localPath);
  job.actions = job.row.insertCell();
  jobs.push(job);
  setState(job, '等待中');
}
async function availableFolder(handle, name) {
  for (let i = 0; i < 1000; i++) {
    const candidate = i ? name + ' (' + i + ')' : name;
    try { await handle.getDirectoryHandle(candidate); }
    catch (error) {
      if (error.name === 'NotFoundError') return handle.getDirectoryHandle(candidate, { create: true });
      if (error.name !== 'TypeMismatchError') throw error;
    }
  }
  throw new Error('同名目录过多');
}
async function plan(entries, sending, directory, localPath, handle) {
  for (const entry of entries) {
    if (entry.unavailable) throw new Error('无法读取 ' + entry.name);
    if (!entry.dir) {
      addJob(entry, sending, directory, localPath, handle);
      continue;
    }
    if (sending) {
      const children = await localList(entry.handle);
      for (let index = 0; index < 1000; index++) {
        const name = index ? entry.name + ' (' + index + ')' : entry.name;
        try { await api(route('mkdir', directory, name), 'POST'); }
        catch (error) {
          if (error.status === 409 && index < 999) continue;
          throw error;
        }
        await plan(children, true, join(directory, name), join(localPath, entry.name), entry.handle);
        break;
      }
    } else {
      const path = join(directory, entry.name);
      const children = await remoteList(path);
      const child = await availableFolder(handle, entry.name);
      await plan(children, false, path, join(localPath, child.name), child);
    }
  }
}
async function enqueue(source) {
  const entries = Array.from(source.selected);
  const directory = remote.path;
  if (!entries.length || !directory) return;
  const sending = source.local;
  if (!sending && !local.stack.at(-1)?.getDirectoryHandle && pickerAvailable) await chooseLocal();
  const handle = local.stack.at(-1);
  if (!sending && !handle?.getDirectoryHandle && entries.some((e) => e.dir))
    throw new Error('接收整个目录需要通过 HTTPS 使用 Chrome 或 Edge 选择本机目录。');
  source.selected.clear();
  render(source);
  try {
    const localPath = sending || handle?.getDirectoryHandle ? local.path : '浏览器下载目录';
    await plan(entries, sending, directory, localPath, handle);
  } finally {
    pump();
    refreshAfterTransfer();
  }
}

async function upload(job) {
  job.file ??= job.entry.file || await job.entry.handle.getFile();
  job.entry.size = job.file.size;
  const saved = await uploadParts(job, {
    file: job.file,
    directory: job.directory,
    onRegister: (controller) => {
      job.controller = controller;
      if (job.stop) controller.abort();
    },
    onProgress: (n) => { job.uploadedBytes = n; updateProgress(job, n); },
    onWireProgress: (n) => updateProgress(job, n),
  });
  const target = join(job.directory, saved.name);
  job.target.textContent = job.target.title = target;
}

async function uniqueFile(handle, original) {
  const dot = original.lastIndexOf('.');
  const base = dot > 0 ? original.slice(0, dot) : original;
  const ext = original.slice(base.length);
  for (let n = 0; n < 1000; n++) {
    const name = n ? base + ' (' + n + ')' + ext : original;
    try { await handle.getFileHandle(name); }
    catch (error) {
      if (error.name === 'NotFoundError') return handle.getFileHandle(name, { create: true });
      if (error.name !== 'TypeMismatchError') throw error;
    }
  }
  throw new Error('同名文件过多');
}
async function download(job) {
  const url = route('read', job.directory, job.entry.name);
  if (!job.handle?.getFileHandle) {
    const form = element('form');
    form.action = url;
    form.method = 'POST';
    form.target = '_blank';
    form.rel = 'noopener';
    document.body.append(form);
    form.submit();
    form.remove();
    return '浏览器保存';
  }
  job.controller = new AbortController();
  const headers = {};
  if (job.current > 0 && job.tag && job.current < job.entry.size) {
    headers.Range = 'bytes=' + job.current + '-';
    headers['If-Range'] = job.tag;
  }
  const response = await fetch(url, { method: 'POST', headers, signal: job.controller.signal });
  if (!response.ok) throw new Error((await response.json()).error || '读取失败');
  if (response.status === 200) {
    if (job.writer) await job.writer.truncate(0);
    job.current = 0;
    job.tag = response.headers.get('ETag');
    job.entry.size = Number(response.headers.get('Content-Length'));
  }
  if (!job.writer) {
    job.output = await uniqueFile(job.handle, job.entry.name);
    job.writer = await job.output.createWritable();
    job.target.textContent = job.target.title = join(job.localPath, job.output.name);
  }
  await job.writer.seek(job.current);
  const reader = response.body.getReader();
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    await job.writer.write(value);
    updateProgress(job, job.current + value.length);
  }
  if (job.current !== job.entry.size) throw new Error('下载中断');
  await job.writer.close();
  job.writer = null;
}
async function discard(job) {
  if (job.uploadId) cancelParts(job);
  if (job.writer) {
    await job.writer.abort().catch(() => {});
    job.writer = null;
  }
  if (job.output) {
    const file = await job.output.getFile().catch(() => null);
    if (file?.size === 0) await job.handle.removeEntry(job.output.name).catch(() => {});
  }
  setState(job, '已取消');
}
function stop(job, cancel) {
  if (terminal(job) || job.stop) return;
  if (job.state === '传输中') {
    job.stop = cancel ? '取消' : '暂停';
    setState(job, '正在停止');
    job.controller?.abort();
  } else if (cancel) return discard(job);
  else if (job.state === '等待中') setState(job, '已暂停');
}
function resume(job) {
  if (!['已暂停', '失败'].includes(job.state)) return;
  setState(job, '等待中');
  pump();
}
let refreshTimer;
function refreshAfterTransfer() {
  clearTimeout(refreshTimer);
  refreshTimer = setTimeout(() => {
    for (const pane of [local, remote]) {
      if (!pane.busy && !pane.selected.size && !pane.find('.path').matches(':focus')) navigate(pane).catch(report);
    }
  }, 400);
}
let running = 0;
async function run(job) {
  running++;
  job.speed = 0;
  job.sampleAt = performance.now();
  job.sampleBytes = job.current;
  setState(job, '传输中');
  try {
    const result = await (job.sending ? upload(job) : download(job));
    setState(job, result || '已完成');
    refreshAfterTransfer();
  } catch (error) {
    if (job.stop === '取消') await discard(job);
    else if (job.stop) setState(job, '已暂停');
    else setState(job, '失败', error.message);
  } finally {
    job.stop = '';
    job.controller = null;
    running--;
    pump();
  }
}
function pump() {
  while (running < 2) {
    const job = jobs.find((j) => j.state === '等待中');
    if (!job) break;
    void run(job);
  }
}
action($('pauseAll'), () => jobs.forEach((j) => stop(j, false)));
action($('resumeAll'), () => jobs.forEach(resume));
action($('clear'), () => {
  for (let i = jobs.length - 1; i >= 0; i--) {
    if (terminal(jobs[i])) jobs.splice(i, 1)[0].row.remove();
  }
  $('noTasks').hidden = jobs.length > 0;
  $('clear').disabled = true;
});
for (const id of ['pauseAll', 'resumeAll', 'clear']) $(id).disabled = true;
window.addEventListener('beforeunload', (event) => {
  if (jobs.some((job) => !terminal(job))) {
    event.preventDefault();
    event.returnValue = true;
  }
});
