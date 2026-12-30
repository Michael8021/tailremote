// Runs before viewer.js: moves file transfers onto the session's direct connection. The web client
// keeps using its two requests, POST /api/files/upload and GET /api/files/download; they go through
// the relay as before whenever there is no direct connection, or it fails halfway.
(() => {
  const OPEN = 1, DATA = 2, CLOSE = 3, CREDIT = 4; // windows/assist/AssistBridge.cpp has the other end.
  const HEADER = 5;
  const PIECE = 16 << 10;
  const WINDOW = 1 << 20;
  const BUFFERED = 256 << 10;
  const SILENCE = 20000;
  const LARGEST = 1 << 30; // A download is put together here before the browser saves it.
  const Native = window.XMLHttpRequest;
  const UPLOAD = '/api/files/upload';
  const DOWNLOAD = '/api/files/download?token=';

  class LinkLost extends Error {}
  let lastId = 0; // Never used twice, as the host may not have heard of the end of an earlier link.

  // Everything goes over one channel. It is never closed: the engine does not know how to, and the
  // browser would give up the whole connection waiting for the answer.
  class Link {
    constructor(pc) {
      this.pc = pc;
      this.streams = new Map();
      this.channel = pc.createDataChannel('files', { priority: 'low' });
      this.channel.binaryType = 'arraybuffer';
      this.channel.bufferedAmountLowThreshold = BUFFERED / 2;
      this.channel.onbufferedamountlow = () => this.wake();
      this.channel.onmessage = ({ data }) => this.receive(data);
      this.channel.onclose = this.channel.onerror = () => this.fail();
      this.ready = new Promise((resolve, reject) => {
        this.channel.onopen = resolve;
        this.lost = () => reject(new LinkLost());
      });
      this.ready.catch(() => {});
      this.opened = Date.now();
      // Closing the connection does not tell its channels.
      this.watch = setInterval(() => {
        const now = Date.now();
        if (pc.connectionState === 'closed' || pc.connectionState === 'failed' || this.channel.readyState === 'closed' ||
            (this.channel.readyState === 'connecting' && now - this.opened > 5000) ||
            [...this.streams.values()].some((s) => now - s.heard > SILENCE)) this.fail();
      }, 1000);
    }

    fail() {
      if (this.dead) return;
      this.dead = true;
      clearInterval(this.watch);
      this.lost();
      for (const stream of this.streams.values()) stream.end(new LinkLost());
      this.streams.clear();
      this.channel.onmessage = this.channel.onbufferedamountlow = null;
    }

    wake() {
      for (const stream of this.streams.values()) stream.wake();
    }

    send(kind, id, payload = new Uint8Array(0)) {
      const frame = new Uint8Array(HEADER + payload.length);
      frame[0] = kind;
      new DataView(frame.buffer).setUint32(1, id);
      frame.set(payload, HEADER);
      try {
        this.channel.send(frame);
      } catch {
        this.fail();
      }
    }

    receive(data) {
      if (!(data instanceof ArrayBuffer) || data.byteLength < HEADER) return;
      const view = new DataView(data);
      const stream = this.streams.get(view.getUint32(1));
      if (!stream) return;
      stream.heard = Date.now();
      const kind = view.getUint8(0);
      if (kind === DATA) stream.take(new Uint8Array(data, HEADER));
      else if (kind === CREDIT) { stream.credit += view.getUint32(HEADER); stream.wake(); }
      else if (kind === CLOSE) { this.streams.delete(stream.id); stream.end(null); }
    }

    open(asked) {
      const stream = new Stream(this, ++lastId);
      this.streams.set(stream.id, stream);
      this.send(OPEN, stream.id, new TextEncoder().encode(JSON.stringify(asked)));
      return stream;
    }
  }

  class Stream {
    constructor(link, id) {
      Object.assign(this, { link, id, credit: WINDOW, consumed: 0, heard: Date.now(), waiting: [], chunks: [], ended: undefined });
    }

    wake() {
      const waiting = this.waiting;
      this.waiting = [];
      for (const resolve of waiting) resolve();
    }
    change() { return new Promise((resolve) => { this.waiting.push(resolve); }); }

    take(bytes) { this.chunks.push(bytes); this.wake(); }
    end(error) { this.ended ??= { error }; this.wake(); }

    // Gives up, unless the other end has finished already.
    close() {
      if (this.link.streams.delete(this.id)) this.link.send(CLOSE, this.id);
      this.end(new LinkLost());
    }

    // Returns false once the host has stopped listening; its answer says why.
    async write(bytes) {
      for (let at = 0; at < bytes.length;) {
        while (!this.ended && (this.credit === 0 || this.link.channel.bufferedAmount > BUFFERED)) await this.change();
        if (this.ended?.error) throw this.ended.error;
        if (this.ended) return false;
        const part = bytes.subarray(at, at + Math.min(PIECE, this.credit));
        this.credit -= part.length;
        this.link.send(DATA, this.id, part);
        this.heard = Date.now();
        at += part.length;
      }
      return true;
    }

    // The next bytes, or null at the end.
    async read() {
      while (!this.chunks.length && !this.ended) await this.change();
      if (!this.chunks.length) {
        if (this.ended.error) throw this.ended.error;
        return null;
      }
      const bytes = this.chunks.shift();
      this.consumed += bytes.length;
      if (this.consumed >= WINDOW / 4 && !this.ended) {
        const grant = new Uint8Array(4);
        new DataView(grant.buffer).setUint32(0, this.consumed);
        this.consumed = 0;
        this.link.send(CREDIT, this.id, grant);
      }
      return bytes;
    }

    // Reads the head of the HTTP response. body() then gives its parts.
    async response() {
      let text = '';
      let rest = null;
      for (;;) {
        const bytes = await this.read();
        if (!bytes) throw new LinkLost();
        const at = text.length;
        text += String.fromCharCode(...bytes.subarray(0, 8192));
        const end = text.indexOf('\r\n\r\n');
        if (end >= 0) {
          rest = bytes.subarray(end + 4 - at);
          text = text.slice(0, end);
          break;
        }
        if (text.length > 65536 || bytes.length > 8192) throw new LinkLost();
      }
      const status = Number(text.match(/^HTTP\/1\.\d (\d{3})/)?.[1]);
      const size = Number(text.match(/\r\ncontent-length: *(\d+)/i)?.[1]);
      if (!status || !Number.isSafeInteger(size)) throw new LinkLost();
      if (status === 100) { // Not asked for, but allowed.
        this.chunks.unshift(rest);
        return this.response();
      }
      const stream = this;
      return {
        status,
        size,
        async *body() {
          let left = size;
          for (let bytes = rest; left > 0;) {
            if (!bytes) throw new LinkLost();
            if (bytes.length > left) bytes = bytes.subarray(0, left);
            left -= bytes.length;
            if (bytes.length) yield bytes;
            if (left > 0) bytes = await stream.read();
          }
        },
      };
    }
  }

  let connection = null; // { pc, isDirect, link, links }
  async function directLink() {
    const current = connection;
    if (!current || current.pc.connectionState !== 'connected' || !await current.isDirect()) return null;
    if (!current.link || current.link.dead) {
      if (++current.links > 3) return null; // Something is wrong with it; do not try with every file.
      current.link = new Link(current.pc);
    }
    await current.link.ready;
    return current.link;
  }

  // ---- Uploads: the web client's XMLHttpRequest ----

  window.XMLHttpRequest = class extends Native {
    #headers = null;
    #run = null;
    #result = null;

    open(method, url, ...rest) {
      this.#headers = method === 'POST' && url === UPLOAD ? {} : null;
      this.#run = this.#result = null;
      super.open(method, url, ...rest);
    }
    setRequestHeader(name, value) {
      if (this.#headers) this.#headers[name] = value;
      super.setRequestHeader(name, value);
    }
    get status() { return this.#result ? this.#result.status : super.status; }
    get responseText() { return this.#result ? this.#result.text : super.responseText; }

    send(body = null) {
      if (!this.#headers || !connection || (body && !(body instanceof Blob))) return super.send(body);
      const run = { stream: null, aborted: false };
      this.#run = run;
      this.#direct(run, body).then((result) => {
        if (run.aborted) return;
        this.#run = null;
        if (result.fallback) {
          console.info('Upload through the relay:', result.error ? String(result.error.stack ?? result.error) : 'no direct connection');
          return super.send(body);
        }
        if (result.lost) return this.dispatchEvent(new ProgressEvent('error'));
        this.#result = result;
        this.dispatchEvent(new ProgressEvent('load'));
      });
    }
    abort() {
      const run = this.#run;
      if (!run) return super.abort();
      this.#run = null;
      run.aborted = true;
      run.stream?.close();
      this.dispatchEvent(new ProgressEvent('abort'));
    }

    async #direct(run, file) {
      const total = file?.size ?? 0;
      let sent = 0;
      try {
        const link = await directLink();
        if (!link) return { fallback: true };
        if (run.aborted) return {};
        const stream = run.stream = link.open({ ...this.#headers, length: String(total) });
        for (let open = true; open && sent < total;) {
          const bytes = new Uint8Array(await file.slice(sent, sent + PIECE * 16).arrayBuffer());
          if (!bytes.length) throw new LinkLost(); // The file has shrunk.
          open = await stream.write(bytes);
          if (open) sent += bytes.length;
          this.upload.dispatchEvent(new ProgressEvent('progress', { lengthComputable: true, loaded: sent, total }));
        }
        const response = await stream.response();
        const parts = [];
        for await (const part of response.body()) parts.push(part);
        const text = await new Blob(parts).text();
        stream.close();
        return { status: response.status, text };
      } catch (error) {
        run.stream?.close();
        // Sent completely but not confirmed: it may have arrived, and a second copy would be wrong.
        return sent < total || !run.stream || !total ? { fallback: true, error } : { lost: true };
      }
    }
  };

  // ---- Downloads: the web client's link ----

  const passed = new WeakSet();
  function throughRelay({ href, name }) {
    const link = document.createElement('a');
    link.href = href;
    link.download = name;
    passed.add(link);
    document.body.append(link);
    link.click();
    link.remove();
  }

  const zh = navigator.language.startsWith('zh');
  const megabytes = (n) => (n / 1048576).toFixed(n < 104857600 ? 1 : 0);
  // One line of the web client's own transfer list. Its list belongs to its uploads.
  function progress(name, size, cancel) {
    const make = (tag, className, ...children) => {
      const element = document.createElement(tag);
      element.className = className;
      element.append(...children);
      return element;
    };
    const button = make('button', 'tqCancel', '×');
    button.type = 'button';
    button.ariaLabel = zh ? '取消' : 'Cancel';
    button.onclick = cancel;
    const fill = make('div', 'tqFill');
    const done = make('span', '');
    const speed = make('span', 'tqMetaRight');
    const row = make('div', 'tqRow status-running', make('div', 'tqTop', make('span', 'tqTitle', name), button),
      make('div', 'tqTrack', fill), make('div', 'tqMeta', done, speed));
    Object.assign(row.style, { width: 'min(340px, calc(100vw - 28px))', boxSizing: 'border-box', borderRadius: '14px', color: '#f4f4f5',
      background: 'rgba(18, 18, 22, 0.84)', border: '1px solid rgba(255, 255, 255, 0.14)', pointerEvents: 'auto', fontVariantNumeric: 'tabular-nums' });
    const started = performance.now();
    let drawn = 0;
    const update = (loaded) => {
      const now = performance.now();
      if (now - drawn < 200 && loaded < size) return;
      drawn = now;
      if (!row.isConnected && now - started > 500) (document.getElementById('transferStack') ?? document.body).prepend(row);
      fill.style.transform = `scaleX(${size ? loaded / size : 1})`;
      done.textContent = `${size ? Math.floor(loaded / size * 100) : 100}% · ${megabytes(loaded)} / ${megabytes(size)} MB`;
      speed.textContent = megabytes(loaded / Math.max(0.2, (now - started) / 1000)) + ' MB/s';
    };
    return { update, remove: () => row.remove() };
  }

  async function download(file) {
    let stream = null;
    let bar = null;
    let cancelled = false;
    try {
      const link = await directLink();
      if (!link) return throughRelay(file);
      stream = link.open({ download: file.token });
      const response = await stream.response();
      if (response.status !== 200 || response.size > LARGEST) throw new LinkLost();
      bar = progress(file.name, response.size, () => { cancelled = true; stream.close(); });
      // Handed to the browser in blocks, which it may keep on disk.
      const blocks = [];
      let parts = [];
      let pending = 0;
      let loaded = 0;
      for await (const part of response.body()) {
        parts.push(part);
        pending += part.length;
        loaded += part.length;
        bar.update(loaded);
        if (pending >= 8 << 20) {
          blocks.push(new Blob(parts));
          parts = [];
          pending = 0;
        }
      }
      stream.close();
      const url = URL.createObjectURL(new Blob([...blocks, ...parts], { type: 'application/octet-stream' }));
      throughRelay({ href: url, name: file.name });
      setTimeout(() => URL.revokeObjectURL(url), 60000);
    } catch {
      stream?.close();
      if (!cancelled) throughRelay(file);
    } finally {
      bar?.remove();
    }
  }

  let last = Promise.resolve(); // One after the other, as several files may come at once.
  document.addEventListener('click', (event) => {
    const link = event.target.closest?.('a[download]');
    const href = link?.getAttribute('href');
    if (!href?.startsWith(DOWNLOAD) || passed.has(link) || !connection) return;
    event.preventDefault();
    const file = { href, name: link.download, token: decodeURIComponent(href.slice(DOWNLOAD.length)) };
    last = last.then(() => download(file));
  }, true);

  window.__trFiles = {
    // The connection of the current session, or null when its host only takes files through the relay.
    use(pc, isDirect) {
      connection?.link?.fail();
      connection = pc && { pc, isDirect, link: null, links: 0 };
    },
  };
})();
