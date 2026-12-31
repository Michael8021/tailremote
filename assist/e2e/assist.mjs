// End to end: real relay, real web client in Chromium, and an assist host.
//   node assist.mjs --relay <bin> --host <TailRemote.exe | TailRemote.app | devhost> [--engine <bin> --video <h264>] [--relay-only | --find-direct | --no-udp]
// --find-direct: only the relay works at first; the session must move to a direct path once there is one.
// --gentle: a Mac somebody uses: no clicks, and its clipboard stays as it is.
// --no-udp: the host's network blocks UDP; its media must come through a WebSocket.
// --trace relay | direct | port: the notes a page keeps of its connection (see trace.go) of a session that
//   stays on the relay, never uses it, or gets through to a port the host never told.
import { execFileSync, spawn, spawnSync } from 'node:child_process';
import { createHash, createHmac } from 'node:crypto';
import { createSocket } from 'node:dgram';
import { closeSync, existsSync, mkdirSync, mkdtempSync, openSync, readFileSync, renameSync, rmSync, writeFileSync } from 'node:fs';
import { homedir, networkInterfaces, tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { parseArgs } from 'node:util';
import { checkSpeaker, launch } from './browser.mjs';

const { values: opt } = parseArgs({
  options: {
    relay: { type: 'string' }, host: { type: 'string' }, engine: { type: 'string' }, video: { type: 'string' },
    'relay-only': { type: 'boolean', default: false }, 'find-direct': { type: 'boolean', default: false },
    'no-udp': { type: 'boolean', default: false }, // Used by nat.sh:
    public: { type: 'string' }, other: { type: 'string' }, 'host-ip': { type: 'string' }, browser: { type: 'string' }, expect: { type: 'string' }, 'max-latency': { type: 'string' }, port: { type: 'string', default: '18790' }, trace: { type: 'string' },
    channel: { type: 'string', default: 'chromium' }, shots: { type: 'string' }, zh: { type: 'boolean', default: false }, gentle: { type: 'boolean', default: false },
  },
});
const windows = process.platform === 'win32';
const mac = opt.host.endsWith('.app'); // Built with its test harness, see UITestHarness.swift.
const app = windows || mac;
// --zh: the host was built to show Chinese.
const label = opt.zh ? { get: '获取连接码', copy: '复制', cancel: '取消', end: '结束' }
  : { get: 'Get code', copy: 'Copy', cancel: 'Cancel', end: 'End' };
const repo = fileURLToPath(new URL('../..', import.meta.url));
const here = fileURLToPath(new URL('.', import.meta.url));
const address = opt.public ?? '127.0.0.1';
const origin = `http://${address}:${opt.port}`;
// The apps always ask ports 3478 and 30140; other hosts leave them free for a local relay.
const stunPort = app ? 3478 : Number(opt.port) - 5000;
const stunAltPort = app ? 30140 : stunPort + 90;
const turnPort = opt['no-udp'] ? stunPort + 1 : stunPort; // Nobody answers the host then.
const lan = opt.public ?? Object.values(networkInterfaces()).flat().find((a) => a.family === 'IPv4' && !a.internal && /^(10|172|192)\./.test(a.address))?.address ?? '127.0.0.1';
const mode = ['relay-only', 'find-direct', 'no-udp'].find((m) => opt[m]) ?? 'direct';
const temp = mkdtempSync(join(tmpdir(), 'assist-'));
// The code an authenticator app shows for this key.
const loginKey = 'GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ';
function loginCode() {
  const period = Buffer.alloc(8);
  period.writeUInt32BE(Math.floor(Date.now() / 30000), 4);
  const mac = createHmac('sha1', '12345678901234567890').update(period).digest();
  return String((mac.readUInt32BE(mac[19] & 15) & 0x7fffffff) % 1000000).padStart(6, '0');
}
const children = [];

function start(command, args, env = {}) {
  const child = spawn(command, args, { env: { ...process.env, ...env } });
  child.log = '';
  for (const s of [child.stdout, child.stderr]) s.on('data', (d) => { child.log += d; });
  child.exited = new Promise((resolve) => child.on('exit', resolve));
  children.push(child);
  return child;
}
async function until(check, what, ms = 25000) {
  for (const end = Date.now() + ms; Date.now() < end; await new Promise((r) => setTimeout(r, 100))) {
    const value = await check();
    if (value) return value;
  }
  throw new Error(`timed out: ${what}`);
}
function assert(ok, what) { if (!ok) throw new Error(what); }
const ui = (...args) => execFileSync('powershell', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', join(here, 'panel.ps1'), ...args], { encoding: 'utf8' });
// Into a file, not a pipe: the program that asks Windows inherits it, and reading a pipe would wait until the prompt is gone.
const rights = (...args) => {
  const file = join(temp, 'rights.txt');
  const out = openSync(file, 'w');
  try { execFileSync('powershell', ['-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', join(here, 'uac.ps1'), ...args], { stdio: ['ignore', out, out] }); }
  catch (e) { throw new Error(`${e.message}\n${readFileSync(file, 'utf8')}`); }
  finally { closeSync(out); }
  return readFileSync(file, 'utf8');
};
// The Mac app says what it shows, one line for every change.
const press = (what) => host.stdin.write(what + '\n');
const shows = (what, ms) => until(() => host.log.trimEnd().split('\n').findLast((l) => l.startsWith('ASSIST ')).match(what), 'panel: ' + what, ms);
const macCode = async () => (await shows(/^ASSIST \w+ code-(\d{6})$/))[1];
const shot = (name) => opt.shots && windows && ui('shot', resolve(opt.shots, `${opt.zh ? 'zh' : 'en'}-${mode}-${name}.png`));

const sha256 = (data) => createHash('sha256').update(data).digest('hex');
const pattern = (size) => { const b = Buffer.alloc(size); for (let i = 0; i < size; i++) b[i] = i % 251; return b; };

// Files both ways, as the web client asks for them: over the direct connection when there is one,
// otherwise through the relay, and through the relay again when the direct connection fails halfway.
// While somebody helps, and only then, the session has the rights of the system: it can answer Windows when that asks
// whether to allow a change, on a desktop that no other program can see or click.
async function checkRights() {
  const during = rights('rights');
  console.log(during);
  assert(/process SYSTEM .*--assist-session/.test(during), 'the session has no system rights');
  assert(!during.includes('service '), 'the service is still there');
  const answer = join(temp, 'allowed.txt');
  const asked = rights('ask', answer);
  console.log(asked);
  assert(asked.includes('consent True') && !existsSync(answer), 'Windows did not ask');
  await page.waitForTimeout(3000);
  if (opt.shots) await page.screenshot({ path: join(opt.shots, 'uac.png') });
  await page.keyboard.press('Alt+KeyY');
  await until(() => existsSync(answer), 'Windows to be told yes', 15000);
}
async function checkNoRights() {
  let left;
  await until(() => {
    left = rights('rights');
    return !/SYSTEM|service |folder /.test(left) && !left.includes('TailRemote Assist\\TailRemote.exe');
  }, 'the system rights to go', 30000).catch((e) => { throw new Error(`${e.message}, left:\n${left}`); });
  console.log('after the end:', left);
}

async function checkFiles(direct) {
  const relayed = [];
  const detours = [];
  page.on('console', (m) => m.text().startsWith('Upload through the relay') && detours.push(m.text()));
  page.on('request', (r) => { const { pathname } = new URL(r.url()); if (pathname.startsWith('/api/files/')) relayed.push(pathname); });
  const upload = (name, size, { cancelAt = Infinity, breakAt = Infinity } = {}) => page.evaluate(async (o) => {
    const data = new Uint8Array(o.size);
    for (let i = 0; i < data.length; i++) data[i] = i % 251;
    const { send } = RTCDataChannel.prototype;
    let messages = 0;
    if (o.breakAt < 2 ** 52) RTCDataChannel.prototype.send = function (m) {
      if (this.label === 'files' && ++messages > o.breakAt) throw new Error('broken on purpose');
      return send.call(this, m);
    };
    const frames = () => document.querySelector('#screen').getVideoPlaybackQuality().totalVideoFrames;
    const before = frames();
    const started = performance.now();
    const xhr = new XMLHttpRequest();
    const result = await new Promise((resolve) => {
      let loaded = 0;
      xhr.open('POST', '/api/files/upload');
      xhr.setRequestHeader('X-Filename', encodeURIComponent(o.name));
      xhr.setRequestHeader('X-Transfer-Id', 'tr-test');
      xhr.setRequestHeader('X-Destination', 'downloads');
      xhr.upload.onprogress = (e) => { loaded = e.loaded; if (loaded > o.cancelAt) xhr.abort(); };
      xhr.onload = () => resolve({ status: xhr.status, body: xhr.responseText, loaded });
      xhr.onerror = () => resolve({ error: 'network' });
      xhr.onabort = () => resolve({ aborted: true });
      xhr.send(new File([data], o.name));
    });
    RTCDataChannel.prototype.send = send;
    const ms = Math.round(performance.now() - started);
    return { ...result, ms, fps: Math.round((frames() - before) / ms * 1000) };
  }, { name, size, cancelAt: Math.min(cancelAt, 2 ** 52), breakAt: Math.min(breakAt, 2 ** 52) });
  const folder = join(homedir(), 'Downloads');
  const arrived = (r, size) => {
    assert(r.status === 200, 'upload: ' + JSON.stringify(r));
    const saved = JSON.parse(r.body);
    let hash = saved.sha256;
    if (app) {
      hash = sha256(readFileSync(join(folder, saved.name)));
      rmSync(join(folder, saved.name));
    }
    assert(saved.size === size && r.loaded === size && hash === sha256(pattern(size)), 'upload arrived damaged: ' + r.body);
  };
  const size = direct ? 40_000_000 : 3_000_000;
  const [up, second] = await Promise.all([upload('hin & 回来.bin', size), upload('second.bin', 1_000_000)]); // As the web client does.
  arrived(up, size);
  arrived(second, 1_000_000);
  arrived(await upload('empty.bin', 0), 0);
  assert(relayed.length === (direct ? 0 : 3), `uploads through the relay: ${relayed.length} ${detours.join('; ')}`);
  if (direct) {
    relayed.length = 0;
    assert((await upload('cancelled.bin', 300_000_000, { cancelAt: 5_000_000 })).aborted, 'upload could not be cancelled');
    if (app) await until(() => !existsSync(join(folder, 'cancelled.bin')), 'removal of the cancelled file', 8000);
    else await until(() => host.log.includes('upload cut off'), 'host told about the cancelled upload', 8000);
    assert(!relayed.length, 'a cancelled upload went on through the relay');
    arrived(await upload('broken.bin', 4_000_000, { breakAt: 100 }), 4_000_000);
    assert(relayed.length === 1, 'a broken direct upload did not move to the relay');
  }

  if (mac && opt.gentle) return console.log(JSON.stringify({ direct, upMBps: Math.round(size / up.ms / 100) / 10, fpsMeanwhile: up.fps }));
  const source = join(temp, 'zurück 回.bin');
  if (app) {
    writeFileSync(source, pattern(size));
    // osascript may be gone before what it copied has arrived, and the clipboard then stays empty.
    if (mac) await until(async () => {
      execFileSync('osascript', ['-e', `set the clipboard to POSIX file "${source}"`]);
      await new Promise((r) => setTimeout(r, 200));
      return execFileSync('osascript', ['-e', 'clipboard info'], { encoding: 'utf8' }).includes('furl');
    }, 'the copied file on the clipboard');
    else execFileSync('powershell', ['-NoProfile', '-Command', 'Set-Clipboard -LiteralPath $env:FILE'], { env: { ...process.env, FILE: source } });
    await page.waitForSelector('#transferToastAction:not([hidden])', { timeout: 15000 });
  }
  const asked = Date.now();
  const [download] = await Promise.all([
    page.waitForEvent('download', { timeout: 60000 }),
    app ? page.click('#transferToastAction') : page.evaluate((o) => {
      const link = document.createElement('a');
      link.href = '/api/files/download?token=' + o.size;
      link.download = o.name;
      document.body.append(link);
      link.click();
      link.remove();
    }, { size, name: 'zurück 回.bin' }),
  ]);
  const got = readFileSync(await download.path());
  const downMs = Date.now() - asked;
  assert(download.suggestedFilename() === 'zurück 回.bin', 'downloaded as ' + download.suggestedFilename());
  assert(sha256(got) === sha256(pattern(size)), `download arrived damaged: ${got.length} bytes`);
  assert(download.url().startsWith('blob:') === direct, 'downloaded from ' + download.url());
  assert(await page.locator('.tqRow').count() === 0, 'the progress of the download stayed');
  console.log(JSON.stringify({ direct, upMBps: Math.round(size / up.ms / 100) / 10, fpsMeanwhile: up.fps, downMBps: Math.round(size / downMs / 100) / 10 }));
}

async function checkTrace() {
  const sent = () => said.filter((r) => r.pathname === '/assist/trace').length;
  const text = () => readFileSync(traceFile('log'), 'utf8');
  if (opt.trace === 'direct') {
    // It may pass through the relay for a moment first.
    const before = await notes();
    await page.waitForTimeout(8000);
    const after = await notes();
    assert(after.length === before.length && before.length <= 1 && before.every((r) => r.result === 'direct'), 'notes: ' + JSON.stringify(after));
    assert(sent() === 0, 'notes were sent without being asked for');
    return;
  }
  if (opt.trace === 'port') {
    const [note] = await until(async () => { const all = await notes(); return all.at(-1)?.result === 'direct' && all.slice(-1); }, 'a note of leaving the relay');
    console.log(JSON.stringify({ note }));
    const told = note.theirs.map((t) => t.split(':').at(-1));
    const met = note.pairs.filter((p) => p.remote.startsWith('prflx') && p.requestsReceived > 0);
    assert(met.length && met.every((p) => !told.includes(p.remote.split(':').at(-1))), 'the new port of the host is not in the note');
    return;
  }
  await until(async () => (await notes()).length >= 2, 'two notes', 40000);
  const polls = said.filter((r) => r.pathname === '/assist/state').slice(-4);
  assert(sent() === 0, 'notes were sent without being asked for');
  assert(polls.at(-1).at - polls[0].at > 13000, 'the page asks more often than every 5 seconds');
  await page.reload();
  await page.waitForFunction(() => document.querySelector('#screen')?.videoWidth > 0, null, { timeout: 30000 });
  await traceOn();
  // What was noted before the switch and before the reload, and what comes after both.
  await until(() => [1, 2].every((load) => traceLog().some((r) => r.load === load)), 'notes of both pages', 45000);
  const log = traceLog();
  assert(new Set(log.map((r) => r.round)).size === log.length, 'notes came twice');
  assert(log.some((r) => r.kind === 'search' && r.pairs?.length), 'no search was noted');
  const secrets = await page.evaluate(() => window.__pcs.at(-1).localDescription.sdp.match(/a=ice-(?:ufrag|pwd):(\S+)/g).map((l) => l.split(':')[1]));
  assert(![...secrets, 'ufrag', 'a=candidate', '10.0.0.'].some((s) => text().includes(s)), 'the notes say too much');
  console.log(JSON.stringify({ notes: log.length, bytes: Math.round(text().length / log.length), posts: sent(), note: log.at(-1) }));
  // The end of the session clears the page's notes.
  const portal = await page.context().newPage();
  await portal.goto(origin + '/assist/');
  await portal.evaluate(() => fetch('/assist/end', { method: 'POST', body: '{}' }));
  await page.waitForURL(origin + '/assist/', { timeout: 10000 });
  await page.waitForSelector('#connect:not([hidden])');
  assert(await page.evaluate(() => sessionStorage.getItem('trTrace')) === null, 'the notes outlived the session');
  await until(() => !existsSync(traceFile('on')), 'the switch to go off', 5000);
}

// Stands in for the public STUN server that the page asks besides the relay.
const otherStun = createSocket('udp4');
otherStun.on('message', (request, from) => {
  const reply = Buffer.alloc(32);
  reply.writeUInt32BE(0x0101000c);
  request.copy(reply, 4, 4, 20);
  reply.writeUInt32BE(0x00200008, 20);
  reply.writeUInt16BE(1, 24);
  reply.writeUInt16BE(from.port ^ 0x2112, 26);
  from.address.split('.').forEach((n, i) => { reply[28 + i] = n ^ request[4 + i]; });
  otherStun.send(reply, from.port, from.address);
});

// The owner's side of it, as deploy.sh trace does it.
const traceFile = (name) => join(temp, 'trace', name);
const traceLog = () => { try { return readFileSync(traceFile('log'), 'utf8').trimEnd().split('\n').map(JSON.parse); } catch { return []; } };
async function traceOn() {
  writeFileSync(traceFile('new'), '');
  renameSync(traceFile('new'), traceFile('on'));
  await until(() => existsSync(traceFile('status')) && readFileSync(traceFile('status'), 'utf8').startsWith('on: '), 'the switch');
}
const notes = () => page.evaluate(() => JSON.parse(sessionStorage.getItem('trTrace')).records);
const said = [];

let relay, host, browser, page;
try {
  await new Promise((ready) => otherStun.bind(stunPort + 95, opt.other ?? lan, ready));
  writeFileSync(join(temp, 'key'), loginKey);
  relay = start(opt.relay, [
    '-listen', `${address}:${opt.port}`, '-origin', origin, '-public-ip', lan, '-turn-port', String(turnPort),
    '-web', join(repo, 'web'), '-portal', join(repo, 'assist/portal'), '-login-key-file', join(temp, 'key'), '-trace-dir', join(temp, 'trace'), ...(opt.public ? ['-turn-listen', opt.public] : ['-allow-private-peers']),
    '-relay-min', String(turnPort + 100), '-relay-max', String(turnPort + 140),
    ...(opt['no-udp'] ? [] : ['-stun-alt-port', String(stunAltPort)]), ...(opt['relay-only'] ? ['-relay-only'] : []),
  ]);
  await until(() => relay.log.includes('assist relay'), 'relay start');

  let code;
  if (windows) {
    // The ordinary app, started the way a person starts it.
    host = start(opt.host, [], { TAILREMOTE_ASSIST_SERVER: origin });
    ui('press', 'TabTailscale');
    // The app's own web client, which the single exe carries inside itself, on the LAN port.
    for (const file of ['', 'app.js', 'style.css', 'icon.svg']) {
      const size = await until(() => fetch('http://127.0.0.1:7444/' + file).then(async (r) => r.ok && (await r.text()).length, () => 0),
        `web client file ${file || 'index.html'}`);
      assert(size > 1000, `web client file ${file} is cut short`);
    }
    // Only an installed app starts at login without being asked; the web client above answers after that is decided.
    const run = spawnSync('reg', ['query', 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run', '/v', 'TailRemote'], { encoding: 'utf8' });
    assert(run.status === 1, 'the portable app starts at login: ' + run.stdout);
    shot('0-tailscale');
    ui('press', 'TabAssist');
    ui('wait', 'AssistPrimary', label.get);
    shot('1-idle');
    ui('press', 'AssistPrimary', label.get);
    ui('wait', 'AssistPrimary', label.copy);
    shot('2-code');
    code = ui('code', label.copy).match(/CODE (\d{6})/)[1];
    ui('press', 'TabTailscale'); // The session must bring its own tab back.
  } else if (mac) {
    host = start(join(opt.host, 'Contents/MacOS/TailRemote'), ['--ui-assist'], { TAILREMOTE_ASSIST_SERVER: origin });
    await until(() => host.log.includes('ASSIST '), 'the Mac app');
    await shows(/ idle$/);
    press('assist');
    press('primary');
    code = await macCode();
    press('tailscale'); // The session must bring its own tab back.
  } else {
    host = start(opt.host, ['-relay', `${origin.replace('http', 'ws')}/assist/agent`, '-engine', opt.engine, '-stun-ip', lan,
      '-stun-port', String(stunPort), '-stun-alt-port', String(stunAltPort), '-host-ip', opt['host-ip'] ?? lan, '-video', opt.video]);
    code = (await until(() => host.log.match(/CODE (\d{6})/), 'code'))[1];
  }

  browser = await launch({
    ...(opt.browser ? { executablePath: opt.browser } : { channel: opt.channel }),
    args: ['--unsafely-treat-insecure-origin-as-secure=' + origin],
  });
  const context = await browser.newContext({ viewport: { width: 1000, height: 640 }, ...(opt.zh ? { locale: 'zh-CN' } : {}) });
  page = await context.newPage();
  const problems = [];
  page.on('console', (m) => m.type() === 'error' && problems.push(m.text()));
  page.on('pageerror', (e) => problems.push(String(e)));
  page.on('request', (r) => { const { pathname } = new URL(r.url()); if (pathname.startsWith('/assist/')) said.push({ pathname, at: Date.now() }); });
  await page.addInitScript(({ relayFirst, other }) => {
    const Native = window.RTCPeerConnection;
    window.__pcs = [];
    window.__lost = [];
    window.__describe = async (pc) => {
      const all = [...(await pc.getStats()).values()];
      const of = (type) => all.filter((s) => s.type === type);
      const end = (id) => { const c = all.find((s) => s.id === id); return `${c?.candidateType} ${c?.address}:${c?.port}`; };
      return { state: `${pc.connectionState} ${pc.iceConnectionState} ${pc.signalingState}`,
        mine: of('local-candidate').map((c) => end(c.id)), theirs: of('remote-candidate').map((c) => end(c.id)),
        pairs: of('candidate-pair').map((p) => `${end(p.localCandidateId)} > ${end(p.remoteCandidateId)} ${p.state} ${p.requestsSent}/${p.responsesReceived}`),
        video: of('inbound-rtp').filter((s) => s.kind === 'video').map((s) => ({ packets: s.packetsReceived, frames: s.framesDecoded, keys: s.keyFramesDecoded, pli: s.pliCount })) };
    };
    window.RTCPeerConnection = class extends Native {
      constructor(config) {
        const text = JSON.stringify(config);
        // Only the servers: a certificate does not survive JSON.
        config = { ...config, iceServers: JSON.parse(JSON.stringify(config?.iceServers ?? []).replace('stun:stun.cloudflare.com:3478', other)) };
        super(relayFirst && text.includes('turn:') ? { ...config, iceTransportPolicy: 'relay' } : config);
        if (!text.includes('turn:')) return; // The one that only asks for addresses.
        window.__pcs.push(this);
        this.addEventListener('iceconnectionstatechange', async () => {
          if (['disconnected', 'failed'].includes(this.iceConnectionState)) window.__lost.push(await window.__describe(this));
        });
      }
    };
  }, { relayFirst: opt['find-direct'], other: `stun:${opt.other ?? lan}:${stunPort + 95}` });
  // The way of the person who needs help: the download starts by itself, and the page shows what comes next.
  // Each system gets its own; the browser says which one it runs on.
  const [link, file] = process.platform === 'darwin' ? ['/download/mac', 'TailRemote.zip'] : ['/download', 'TailRemote.exe'];
  await page.route('**' + link, (route) => route.fulfill({ headers: { 'content-disposition': `attachment; filename="${file}"` }, contentType: 'application/octet-stream', body: 'exe' }));
  // Chromium drops what it loads when an address appears, as while nat.sh sets up the other networks.
  await until(() => page.goto(origin + '/').then(() => true, (error) => {
    if (error.message.includes('ERR_NETWORK_CHANGED')) return false;
    throw error;
  }), 'a network that stays');
  const [exe] = await Promise.all([page.waitForEvent('download'), page.click('footer a')]);
  assert(exe.suggestedFilename() === file && page.url() === origin + '/get', 'the download shows no guide');
  await page.goto(origin + '/');
  await page.type('#login:not([hidden]) #totp', loginCode());
  await page.waitForSelector('#connect:not([hidden])');
  assert(await page.evaluate(() => fetch('/api/status').then((r) => r.status)) === 409, 'reachable without a code');
  problems.length = 0; // The refusal just provoked is logged by the browser.
  let sessionID;
  let blocked = opt['find-direct'];
  const attempts = [];
  // Neither side learns where the other really is.
  const hide = (sdp) => sdp.replace(/^(a=candidate:(?:\S+ ){4})\S+ (\d+) typ (host|srflx).*$/gm, '$1192.0.2.1 $2 typ $3');
  if (opt['no-udp']) {
    await page.route(/\/api\/(offer|sessions\/[^/]+\/audio)$/, async (route) => {
      const body = route.request().postDataJSON();
      const response = await route.fetch({ postData: { ...body, sdp: hide(body.sdp.replaceAll('typ relay', 'typ srflx')) } });
      const answer = await response.json();
      await route.fulfill({ response, json: { ...answer, sdp: hide(answer.sdp) } });
    });
  }
  if (blocked) {
    await page.route(/\/api\/sessions\/[^/]+\/audio$/, async (route) => {
      const hidden = blocked;
      const body = route.request().postDataJSON();
      attempts.push({ hidden, relay: body.sdp.includes('typ relay') });
      const response = await route.fetch(hidden ? { postData: { ...body, sdp: hide(body.sdp) } } : {});
      const answer = await response.json();
      await route.fulfill({ response, json: hidden && answer.sdp ? { ...answer, sdp: hide(answer.sdp) } : answer });
    });
  }
  page.on('response', async (r) => {
    if (r.url() === origin + '/api/offer' && r.ok()) ({ sessionID } = await r.json());
  });
  const asked = Date.now();
  await page.type('#code', code);
  await page.waitForURL(origin + '/');
  await page.waitForFunction(() => document.querySelector('#screen')?.videoWidth > 0, null, { timeout: 30000 });
  const firstFrameMs = Date.now() - asked;
  if (opt.zh) await page.waitForSelector('#transferToastDismiss[aria-label="关闭"]', { state: 'attached', timeout: 5000 });
  if (mac) await shows(/^ASSIST assist active$/);
  shot('3-active');
  await page.mouse.move(400, 300);
  if (!opt.gentle) await page.mouse.click(420, 320);
  await page.waitForTimeout(1500);
  const notice = await page.locator('#transferToastText').innerText();
  assert(!notice, `a click on the desktop brings a notice: ${notice}`);
  await page.waitForTimeout(3500);
  if (windows && !opt.zh && !opt['find-direct']) await checkRights(); // It takes longer than the first search for a direct path.
  const pathShown = () => page.evaluate((id) => fetch(`/api/sessions/${id}/stats`).then((r) => r.json()).then((s) => s.networkPath), sessionID);
  if (opt['no-udp']) {
    await page.waitForTimeout(10000);
    assert(await pathShown() === 'peer-relay · UDP blocked on their network', 'wrong reason: ' + await pathShown());
  }
  if (opt.expect) {
    let seen;
    await until(async () => (seen = await pathShown()) === opt.expect, `path "${opt.expect}"`, 45000).catch((e) => { throw new Error(`${e.message}, last seen "${seen}"`); });
    console.log(JSON.stringify({ pathMs: Date.now() - asked - firstFrameMs }));
    // From the host's engine to this screen. Both run on the same computer, whose steady clock Node
    // reads too; the time of day may jump in between.
    const began = Number(host.log.match(/started ([\d.]+)/)[1]);
    let zero, quickest = Infinity;
    for (let i = 0; i < 30; i++) {
      const before = Number(process.hrtime.bigint()) / 1e6;
      const page0 = await page.evaluate(() => performance.now());
      const took = Number(process.hrtime.bigint()) / 1e6 - before;
      if (took < quickest) { quickest = took; zero = before + took / 2 - page0; }
    }
    const latency = await page.evaluate(async (offset) => {
      const video = document.querySelector('#screen');
      const late = [];
      const note = (_, m) => { late.push(m.presentationTime + offset - m.rtpTimestamp / 90); video.requestVideoFrameCallback(note); };
      video.requestVideoFrameCallback(note);
      await new Promise((r) => setTimeout(r, 10000));
      late.sort((a, b) => a - b);
      const at = (p) => Math.round(late[Math.floor((late.length - 1) * p)]);
      return { fps: Math.round(late.length / 10), p50: at(0.5), p90: at(0.9), p99: at(0.99) };
    }, zero - began);
    console.log(JSON.stringify({ latency }));
    assert(latency.fps >= 30, `only ${latency.fps} frames a second`);
    if (opt['max-latency']) assert(latency.p50 <= Number(opt['max-latency']), `median latency ${latency.p50} ms, limit ${opt['max-latency']}`);
  }
  if (!opt['max-latency']) {
  if (opt['find-direct']) {
    assert(await pathShown() === 'peer-relay', 'did not start on the relay');
    await page.evaluate(() => {
      window.__gap = 0;
      let last = performance.now();
      const video = document.querySelector('#screen');
      const frame = (now) => { window.__gap = Math.max(window.__gap, now - last); last = now; video.requestVideoFrameCallback(frame); };
      video.requestVideoFrameCallback(frame);
    });
    const gap = () => page.evaluate(() => { const gap = Math.round(window.__gap); window.__gap = 0; return gap; });
    await until(() => attempts.length >= 1, 'first search for a direct path', 40000);
    await page.waitForTimeout(14000);
    const failedSearchGapMs = await gap();
    assert(await pathShown() === 'peer-relay · no direct path found', 'left the relay without a direct path: ' + await pathShown());
    blocked = false;
    const open = Date.now();
    await until(async () => await pathShown() === 'direct', 'switch to the direct path', 40000);
    const switchMs = Date.now() - open;
    await page.waitForTimeout(35000); // Longer than the consent check: the old path must not be needed any more.
    assert(await pathShown() === 'direct', 'did not stay on the direct path');
    const switchGapMs = await gap();
    console.log(JSON.stringify({ failedSearchGapMs, switchMs, switchGapMs, attempts: attempts.length }));
    assert(Math.max(failedSearchGapMs, switchGapMs) < 1000, 'the picture stopped');
    assert(!attempts.some((a) => a.relay), 'a search used the relay');
    assert(await page.evaluate(() => window.__pcs.length) === 1, 'the session was rebuilt');
    // Every round on the relay left a note, and so did leaving it. They come once asked for, not before.
    const kept = await notes();
    assert(kept.length >= 3 && kept[0].kind === 'first' && kept.slice(0, -1).every((r) => r.result === 'relay') && kept.at(-1).result === 'direct', 'notes: ' + JSON.stringify(kept));
    assert(!said.some((r) => r.pathname === '/assist/trace'), 'notes were sent without being asked for');
    await traceOn();
    await until(() => traceLog().length === kept.length, 'the notes', 15000);
    await page.waitForTimeout(11000);
    assert(traceLog().length === kept.length && (await notes()).length === kept.length, 'a direct connection leaves notes, or they come twice');
    console.log(JSON.stringify({ notes: kept.length, bytes: Math.round(readFileSync(traceFile('log')).length / kept.length) }));
  }
  if (opt.trace) await checkTrace();
  if (opt.trace !== 'relay') { // That one has ended.
  const stats = await page.evaluate(async () => {
    const all = [...(await window.__pcs.at(-1).getStats()).values()];
    const pair = all.find((s) => s.type === 'candidate-pair' && s.state === 'succeeded' && s.nominated && s.id === (all.find((t) => t.type === 'transport')?.selectedCandidatePairId ?? s.id));
    const video = all.find((s) => s.type === 'inbound-rtp' && s.kind === 'video');
    const type = (id) => all.find((s) => s.id === id)?.candidateType;
    const input = all.find((s) => s.type === 'data-channel' && s.label === 'input');
    return { local: type(pair?.localCandidateId), remote: type(pair?.remoteCandidateId), decoded: video?.framesDecoded,
      width: video?.frameWidth, height: video?.frameHeight, codec: all.find((s) => s.id === video?.codecId)?.mimeType, inputSent: input?.messagesSent };
  });
  const answer = await page.evaluate(() => window.__pcs.at(-1).remoteDescription.sdp);
  const offer = await page.evaluate(() => window.__pcs.at(-1).localDescription.sdp);
  console.log(JSON.stringify({ firstFrameMs, ...stats }));
  assert(stats.decoded > 0, 'no video decoded');
  assert(stats.inputSent > 0, 'no input sent');
  assert(opt['no-udp'] || opt.expect?.includes('UDP') || answer.includes('typ srflx'), 'host did not offer its public address');
  if (opt['no-udp']) assert(stats.remote === 'relay' && stats.decoded > 200, 'media did not come through the WebSocket');
  // Addresses of any other track are never used, but the host would try them.
  assert(!offer.split('\nm=').slice(2).some((track) => track.includes('a=candidate:')), 'offer carries addresses of unused transports');
  if (opt['relay-only']) assert(stats.local === 'relay', 'media bypassed TURN');
  if (windows) {
    // The picture alone proves nothing: upstream's stand-in for tests, 640x480, was once taken for the desktop.
    const real = execFileSync('powershell', ['-NoProfile', '-Command', 'Add-Type -AssemblyName System.Windows.Forms; $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds; "$($b.Width)x$($b.Height)"'], { encoding: 'utf8' }).trim();
    const { displays } = await page.evaluate(() => fetch('/api/status').then((r) => r.json()));
    const told = displays.map((d) => `${d.pixelWidth}x${d.pixelHeight}`);
    console.log(JSON.stringify({ real, told }));
    assert(told.includes(real), `the screen is ${real}, the viewer was told ${told}`);
    assert(Math.abs(stats.width / stats.height - real.split('x')[0] / real.split('x')[1]) < 0.02, `the picture is ${stats.width}x${stats.height} of a screen of ${real}`);
  }
  const shown = await page.evaluate((id) => fetch(`/api/sessions/${id}/stats`).then((r) => r.json()), sessionID);
  assert(shown.networkPath.startsWith([stats.local, stats.remote].includes('relay') ? 'peer-relay' : 'direct'), 'wrong connection path shown');
  checkSpeaker();
  if (opt.shots) {
    mkdirSync(opt.shots, { recursive: true });
    await page.screenshot({ path: join(opt.shots, 'desktop.png') });
  }
  await checkFiles(shown.networkPath === 'direct');
  assert(problems.length === 0, 'page errors: ' + problems.join(' | '));

  // Reloading keeps the session; closing the page ends it for both sides at once.
  await page.reload();
  await page.waitForFunction(() => document.querySelector('#screen')?.videoWidth > 0, null, { timeout: 30000 });
  const portal = await context.newPage();
  await portal.goto(origin + '/assist/');
  const status = () => portal.evaluate(() => fetch('/api/status').then((r) => r.status));
  assert(await status() === 200, 'reloading ended the session');
  const closed = Date.now();
  await page.close({ runBeforeUnload: true });
  if (windows) ui('wait', 'AssistPrimary', label.get);
  else if (mac) await shows(/ idle$/, 5000);
  else await until(() => host.log.includes('ended'), 'host told about the closed page', 5000);
  console.log(JSON.stringify({ hostFreeMs: Date.now() - closed }));
  assert(await status() === 409, 'still reachable after closing the page');

  // The person ends it: the viewer must fall back to the portal and lose access.
  if (app) {
    if (windows) ui('press', 'AssistPrimary', label.get);
    else press('primary');
    code = windows ? ui('code', label.copy).match(/CODE (\d{6})/)[1] : await macCode();
    page = portal;
    await page.waitForSelector('#connect:not([hidden])');
    await page.fill('#code', code);
    await page.waitForURL(origin + '/');
    if (windows) ui('press', 'AssistSecondary', label.end);
    else press('secondary');
    await page.waitForURL(origin + '/assist/', { timeout: 10000 });
    assert(await status() === 409, 'still reachable after the end');
    if (windows) { // Ready for the next session.
      ui('press', 'AssistPrimary', label.get);
      ui('press', 'AssistSecondary', label.cancel);
      await checkNoRights();
    } else {
      press('primary');
      await macCode();
      press('secondary');
      await shows(/ idle$/);
    }
    assert(host.exitCode === null, 'the app went away with the session');
  }
  }
  }
  console.log('PASS');
} catch (error) {
  console.error('FAIL', error.message);
  if (windows) try { console.error('panel', ui('names')), shot('failure'); } catch {}
  console.error('host', host?.log.slice(-6000), '\nrelay', relay?.log.slice(-1500), '\nurl', page?.url());
  // Where a session that shows nothing got stuck. Each on its own: a page that never connected has no notes.
  for (const [name, read] of [
    ['notes', () => page.evaluate(() => (JSON.parse(sessionStorage.getItem('trTrace'))?.records ?? []).map(({ round, kind, result, error }) => ({ round, kind, result, error })))],
    ['lost', () => page.evaluate(() => window.__lost)], // A closed connection has no numbers left, so they were kept.
    ['connections', () => page.evaluate(() => Promise.all((window.__pcs ?? []).map(window.__describe)))],
  ]) await read().then((seen) => console.error(name, JSON.stringify(seen)), (e) => console.error(name, e.message));
  if (opt.shots && page) { mkdirSync(opt.shots, { recursive: true }); await page.screenshot({ path: join(opt.shots, 'failure.png') }).catch(() => {}); }
  process.exitCode = 1;
} finally {
  otherStun.close();
  await browser?.close();
  if (windows) try { ui('close'); } catch {}
  for (const child of children) child.kill();
  await Promise.race([Promise.all(children.map((c) => c.exited)), new Promise((r) => setTimeout(r, 3000).unref())]);
  try { rmSync(temp, { recursive: true, force: true }); } catch {} // Windows keeps the files of a program that still runs.
}
