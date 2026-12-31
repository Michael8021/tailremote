// How long a frame takes from the host's engine to the screen of a real browser, on several networks.
//   node latency.mjs <host binary> <h264 with access unit delimiters> [network,...] [seconds]
// Fails when a network is slower than its limit, for example after merging a new upstream version.
import { spawn } from 'node:child_process';
import { createSocket } from 'node:dgram';
import { createServer } from 'node:http';
import { readFileSync } from 'node:fs';
import { networkInterfaces } from 'node:os';
import { checkSpeaker, launch } from '../browser.mjs';

const [, , bin, video, only = '', seconds = '10'] = process.argv;
const D = Number(seconds) * 1000;
const lan = Object.values(networkInterfaces()).flat().find((a) => a.family === 'IPv4' && !a.internal && /^(10|172|192)\./.test(a.address)).address;
// delay and jitter one way in ms; hold: stalls per second that keep every packet for lo to hi ms, as
// Wi-Fi does; rate in Mbps with a queue in bytes. fill: the picture uses all of the
// bitrate it may, always or in moves with rests between. limit, p90: in ms, generous for slow machines.
const networks = {
  lan: { delay: 0.5, limit: 25 },
  wifi: { delay: 5, jitter: 3, hold: 2, lo: 60, hi: 100, limit: 35 },
  badwifi: { delay: 5, jitter: 3, hold: 1.5, lo: 100, hi: 300, limit: 45 },
  wan: { delay: 30, jitter: 10, limit: 65 },
  lossy: { delay: 40, jitter: 5, loss: 0.01, limit: 85, p90: 95 },
  slow: { delay: 12, rate: 8, queue: 100000, limit: 45 },
  full: { delay: 12, rate: 10, queue: 200000, fill: 'fill', limit: 80, p90: 90 },
  moves: { delay: 7, rate: 20, queue: 300000, fill: 'moves', limit: 45, p90: 80 },
};

const server = createServer((q, r) => {
  const script = /^\/[\w-]+\.js$/.test(q.url); // The page's module, and those it imports.
  r.setHeader('content-type', script ? 'text/javascript' : 'text/html');
  r.end(script ? readFileSync(new URL('../../../web' + q.url, import.meta.url)) : '<video id=v autoplay playsinline></video>');
}).listen(0, '127.0.0.1');
await new Promise((r) => server.once('listening', r));

async function proxy(net, target) {
  let seed = 42;
  const random = () => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) / 0x7fffffff;
  const viewer = createSocket('udp4');
  const host = createSocket('udp4');
  const queues = [[], []];
  const last = [0, 0];
  const start = performance.now();
  let peer, linkFree = 0, holdFrom = 0, holdTo = 0, nextHold = start + 1500, live = true;
  const heldUntil = (t) => {
    if (!net.hold) return 0;
    while (t > holdTo && t > nextHold) {
      holdFrom = nextHold;
      holdTo = holdFrom + net.lo + random() * (net.hi - net.lo);
      nextHold = holdTo - Math.log(random() + 1e-6) / net.hold * 1000;
    }
    return t >= holdFrom && t < holdTo ? holdTo : 0;
  };
  const push = (way, message) => {
    if (!live) return;
    const t = performance.now();
    if (net.loss && t - start > 1500 && random() < net.loss) return;
    let at = t;
    if (way === 1 && net.rate) {
      if ((linkFree - t) * net.rate * 125 > net.queue) return;
      at = linkFree = Math.max(linkFree, t) + message.length / (net.rate * 125);
    }
    at = last[way] = Math.max(at + net.delay + (net.jitter ?? 0) * random(), heldUntil(t), last[way]);
    queues[way].push([at, message]);
  };
  viewer.on('message', (m, from) => { peer = from; push(0, m); });
  host.on('message', (m) => push(1, m));
  await new Promise((r) => viewer.bind(0, lan, () => host.bind(0, lan, r)));
  (function pump() {
    if (!live) return;
    const t = performance.now();
    while (queues[0][0]?.[0] <= t) host.send(queues[0].shift()[1], target, lan);
    while (queues[1][0]?.[0] <= t) viewer.send(queues[1].shift()[1], peer.port, peer.address);
    setTimeout(pump, 0.5);
  })();
  return { port: viewer.address().port, close() { live = false; viewer.close(); host.close(); } };
}

const browser = await launch({ channel: process.env.CHANNEL, args: ['--disable-features=WebRtcHideLocalIpsWithMdns'] });
async function measure(net) {
  const context = await browser.newContext();
  const page = await context.newPage();
  await page.goto(`http://127.0.0.1:${server.address().port}/`);
  const offer = await page.evaluate(async () => {
    const pc = window.pc = new RTCPeerConnection({ bundlePolicy: 'max-bundle' });
    for (const kind of ['video', 'audio']) pc.addTransceiver(kind, { direction: 'recvonly' });
    pc.createDataChannel('input');
    const gathered = new Promise((r) => { pc.onicegatheringstatechange = () => pc.iceGatheringState === 'complete' && r(); });
    await pc.setLocalDescription(await pc.createOffer());
    await gathered;
    return pc.localDescription.sdp;
  });
  const host = spawn(bin, [lan, video, ...(net.fill ? [net.fill] : [])], { stdio: ['pipe', 'pipe', 'inherit'] });
  let out = '';
  host.stdout.on('data', (d) => { out += d; });
  // Without the page's own addresses the host can only answer through the proxy.
  host.stdin.end(offer.replace(/a=candidate:.*\r\n/g, ''));
  while (!/\0[\d.]+\n/.test(out)) {
    if (host.exitCode !== null) throw new Error(`host exited with ${host.exitCode}`);
    await new Promise((r) => setTimeout(r, 20));
  }
  const [answer, began] = out.split('\0');
  const port = Number(answer.match(/a=candidate:\S+ 1 udp \d+ \S+ (\d+)/i)[1]);
  const link = await proxy(net, port);
  // The host, Node and the page share a steady clock but count from different moments.
  let zero, quickest = Infinity;
  for (let i = 0; i < 30; i++) {
    const before = Number(process.hrtime.bigint()) / 1e6;
    const page0 = await page.evaluate(() => performance.now());
    const took = Number(process.hrtime.bigint()) / 1e6 - before;
    if (took < quickest) { quickest = took; zero = before + took / 2 - page0; }
  }
  const result = await page.evaluate(async ({ sdp, began, D }) => {
    const { createJitterBufferController } = await import('/codec.js');
    const video = document.querySelector('#v');
    const stream = new MediaStream();
    const buffer = createJitterBufferController(pc, () => true);
    const shown = [];
    pc.ontrack = ({ track, receiver }) => {
      stream.addTrack(track);
      if (track.kind !== 'video') return;
      buffer.setReceiver(receiver);
      video.srcObject = stream;
      video.play();
    };
    pc.onconnectionstatechange = () => pc.connectionState === 'connected' && buffer.start();
    const note = (_, m) => { shown.push([m.presentationTime, m.rtpTimestamp]); video.requestVideoFrameCallback(note); };
    video.requestVideoFrameCallback(note);
    await pc.setRemoteDescription({ type: 'answer', sdp });
    await new Promise((r) => setTimeout(r, D + 3000));
    const from = performance.now() - D;
    const late = shown.filter(([at]) => at > from).map(([at, rtp]) => at - began - rtp / 90).sort((a, b) => a - b);
    const at = (p) => Math.round(late[Math.floor((late.length - 1) * p)]);
    return { fps: Math.round(late.length / D * 1000), p50: at(0.5), p90: at(0.9), p99: at(0.99) };
  }, { sdp: answer.replaceAll(` ${port} `, ` ${link.port} `), began: Number(began) - zero, D });
  checkSpeaker();
  host.kill();
  link.close();
  await context.close();
  return result;
}

let failed = false;
const names = Object.keys(networks).filter((n) => !only || only.split(',').includes(n));
const results = {};
const waiting = [...names];
await Promise.all([1, 2, 3].map(async () => { for (let n; (n = waiting.shift());) results[n] = await measure(networks[n]); }));
for (const n of names) {
  const r = results[n];
  const ok = r.fps >= 15 && r.p50 <= networks[n].limit && r.p90 <= (networks[n].p90 ?? Infinity);
  failed ||= !ok;
  console.log(`${ok ? 'ok  ' : 'SLOW'} ${n.padEnd(8)} median ${r.p50} ms (limit ${networks[n].limit}), p90 ${r.p90}, p99 ${r.p99}, ${r.fps} fps`);
}
await browser.close();
process.exit(failed ? 1 : 0);
