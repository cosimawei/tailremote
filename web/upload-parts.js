import { t } from './i18n.js';

const endpoint = '/api/files/part';
const partSize = 64 * 1024 * 1024;

function newId() {
  const bytes = crypto.getRandomValues(new Uint8Array(16));
  return Array.from(bytes, (value) => value.toString(16).padStart(2, '0')).join('');
}

export function cancelParts(item) {
  void fetch(endpoint, {
    method: 'POST',
    headers: { 'X-Upload-Id': item.uploadId, 'X-Cancel': '1' },
  }).catch(() => {});
}

function requestPart(headers, data, signal, onBytes) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    const cancel = () => xhr.abort();
    signal.throwIfAborted();
    xhr.open('POST', endpoint);
    for (const [key, value] of Object.entries(headers)) xhr.setRequestHeader(key, value);
    xhr.responseType = 'json';
    xhr.upload.onprogress = (event) => onBytes?.(event.loaded);
    xhr.onload = () => resolve({ status: xhr.status, data: xhr.response });
    xhr.onerror = () => reject(new TypeError('网络已断开'));
    xhr.onabort = () => reject(new DOMException('已暂停', 'AbortError'));
    xhr.onloadend = () => signal.removeEventListener('abort', cancel);
    signal.addEventListener('abort', cancel, { once: true });
    xhr.send(data);
  });
}

// 重连先查询实际写入量。应答丢失时也能从主机已落盘的位置继续。
async function sendSelected(item, options) {
  const { file, directory, onRegister, onProgress, onWireProgress, destination, destPath, relPath, transferId } = options;
  const controller = new AbortController();
  onRegister?.(controller);
  const headers = {
    'X-Filename': encodeURIComponent(file.name),
    'X-Total': String(file.size),
    'Content-Type': 'application/octet-stream',
  };
  if (directory) headers['X-Directory'] = encodeURIComponent(directory);
  if (destination) headers['X-Destination'] = destination;
  if (destPath) headers['X-Destination-Path'] = encodeURIComponent(destPath);
  if (relPath) headers['X-Relative-Path'] = encodeURIComponent(relPath);
  if (transferId) headers['X-Transfer-Id'] = transferId;
  function progress(bytes) {
    item.uploadedBytes = bytes;
    onProgress?.(bytes);
  }
  let query = Boolean(item.uploadId);
  item.uploadId ??= newId();
  let retries = 0;
  for (;;) {
    const start = item.uploadedBytes;
    const end = Math.min(file.size, start + partSize);
    const fields = { ...headers, 'X-Upload-Id': item.uploadId, 'X-Offset': String(start) };
    if (query) fields['X-Query'] = '1';
    let reply;
    try {
      reply = await requestPart(fields, query ? null : file.slice(start, end), controller.signal,
        (bytes) => onWireProgress?.(start + bytes));
      if (reply.status === 423) throw new TypeError('主机正在确认进度');
    } catch (error) {
      if (controller.signal.aborted || retries >= 4) throw error;
      await new Promise((resolve) => setTimeout(resolve, 500 * 2 ** retries));
      retries++;
      query = true;
      continue;
    }
    if (query && reply.status === 410) {
      item.uploadId = newId();
      progress(0);
      query = false;
      continue;
    }
    const next = reply.data?.offset;
    if (reply.status !== 200 || !Number.isSafeInteger(next) || next < start ||
        next > file.size || (!query && next !== end))
      throw new Error(reply.data?.error || '主机未确认文件进度');
    if (next > start) retries = 0;
    progress(next);
    if (next === file.size) return reply.data;
    query = false;
  }
}

export async function uploadParts(item, options) {
  if (options.directory !== undefined) return sendSelected(item, options);
  // 旧版主机只接受原始分段协议。
  const { file, onProgress, onRegister } = options;
  item.uploadId ??= newId();
  const controller = new AbortController();
  onRegister(controller);
  const name = encodeURIComponent(file.name);
  let retries = 0;
  let restarted = false;
  while (item.uploadedBytes < file.size) {
    const offset = item.uploadedBytes;
    const end = Math.min(file.size, offset + 512 * 1024);
    const request = new AbortController();
    const cancel = () => request.abort();
    controller.signal.throwIfAborted();
    controller.signal.addEventListener('abort', cancel, { once: true });
    const timer = setTimeout(cancel, 60000);
    let response;
    let result;
    try {
      response = await fetch(endpoint, {
        method: 'POST',
        signal: request.signal,
        headers: {
          'X-Upload-Id': item.uploadId,
          'X-Filename': name,
          'X-Offset': String(offset),
          'X-Total': String(file.size),
          'Content-Type': 'application/octet-stream',
        },
        body: file.slice(offset, end),
      });
      result = await response.json();
    } catch {
      if (controller.signal.aborted) throw Object.assign(new Error(t('transfer.cancelled')), { aborted: true });
      if (retries >= 3) throw new Error(t('transfer.networkError'));
      await new Promise((resolve) => setTimeout(resolve, 500 * 2 ** retries));
      retries++;
      continue;
    } finally {
      clearTimeout(timer);
      controller.signal.removeEventListener('abort', cancel);
    }
    if (response.status === 410 && offset > 0 && !restarted) {
      restarted = true;
      item.uploadId = newId();
      onProgress(0);
      continue;
    }
    if (!response.ok || result.offset !== end) throw new Error(result.error || t('transfer.uploadFailed'));
    retries = 0;
    onProgress(end);
    if (end === file.size) return result;
  }
}
