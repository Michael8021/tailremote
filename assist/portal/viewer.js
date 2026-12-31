// Runs before the TailRemote web client on assist pages: adds STUN/TURN and makes the
// offer carry its candidates, because the host sits behind a NAT and cannot be dialed first.
(() => {
  const { iceServers, relayOnly, page, trace: traceID } = window.__trAssist;
  const Native = window.RTCPeerConnection;
  // Only ever asked for our public address. Not our server: proxies are often told to leave that one alone.
  const otherStun = 'stun:stun.cloudflare.com:3478';
  const ofScheme = (scheme) => iceServers.map((server) => ({ ...server, urls: [server.urls].flat().filter((url) => url.startsWith(scheme)) }))
    .filter((server) => server.urls.length);
  let latest = null;
  let session = null;
  let switching = null;
  let asked = {};

  // One transport for everything. Otherwise each track gathers its own addresses, only the
  // first track's are used, and the host may be given ones that nobody listens on.
  const configuration = (servers) => ({ iceServers: servers, iceTransportPolicy: relayOnly ? 'relay' : 'all', bundlePolicy: 'max-bundle' });

  // restarted: the state still says "complete" of the last time, so only the events count.
  const gathered = (pc, enough, restarted = false) => new Promise((resolve) => {
    if (!restarted && pc.iceGatheringState === 'complete') return resolve();
    const seen = new Set();
    const done = () => {
      clearTimeout(timer);
      pc.removeEventListener('icecandidate', check);
      resolve();
    };
    const check = ({ candidate }) => {
      // The public address takes no longer than the relay, unless UDP is blocked and it never comes.
      if (candidate?.type === 'relay' && !seen.has('relay')) {
        clearTimeout(timer);
        timer = setTimeout(done, 1000);
      }
      if (candidate) seen.add(candidate.type);
      if (!candidate || enough(seen)) done();
    };
    let timer = setTimeout(done, restarted ? 1500 : 4000);
    pc.addEventListener('icecandidate', check);
  });

  if (Native) {
    window.RTCPeerConnection = class extends Native {
      constructor(config = {}) {
        super({ ...config, ...configuration(iceServers) });
        latest = this;
      }

      // The web client negotiates sound on the same connection.
      async createOffer(...args) {
        await switching;
        return super.createOffer(...args);
      }

      async setLocalDescription(...args) {
        await super.setLocalDescription(...args);
        await gathered(this, (seen) => seen.has('relay') && (relayOnly || seen.has('srflx')));
      }
    };
  }

  function pairInUse(report) {
    const all = [...report.values()];
    return report.get(all.find((s) => s.type === 'transport')?.selectedCandidatePairId) ??
      all.find((s) => s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded');
  }
  const throughRelay = (report, pair) => pair && [pair.localCandidateId, pair.remoteCandidateId].some((id) => report.get(id)?.candidateType === 'relay');
  async function isRelayed(pc) {
    const report = await pc.getStats();
    return throughRelay(report, pairInUse(report));
  }

  // What a session on the relay tried, to find out later on which side its packets got lost. The notes
  // stay in this tab unless the server asks for them (deploy.sh trace). They only read what the browser
  // counted anyway, and nothing that goes wrong here may disturb the connection.
  const trace = (() => {
    const key = 'trTrace';
    const counters = ['requestsSent', 'responsesReceived', 'requestsReceived', 'responsesSent'];
    let log = { id: traceID, loads: 0, rounds: 0, records: [] };
    let open = null;
    let sending = false;
    let over = false;
    try {
      const old = JSON.parse(sessionStorage.getItem(key));
      if (old?.id === traceID && Array.isArray(old.records)) log = old;
    } catch {}
    log.loads++;
    const save = () => { try { if (!over) sessionStorage.setItem(key, JSON.stringify(log)); } catch {} };
    save();

    const isPrivate = (a) => /^(10|127|169\.254|192\.168|172\.(1[6-9]|2\d|3[01])|100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7]))\.|^(f[cd]|fe[89ab]|::1$)|\.local$/i.test(a);
    const place = (type, address, port) => `${type} ${!address ? '' : isPrivate(address) ? 'lan' : address.includes(':') ? `[${address}]` : address}:${port}`;
    const end = (c, mine) => mine && c.candidateType === 'host' ? 'host' : place(c.candidateType, c.address ?? c.ip, c.port);
    const offered = (description, wanted) => [...new Set([...(description?.sdp ?? '').matchAll(/^a=candidate:(?:\S+ ){4}(\S+) (\d+) typ (\w+)/gm)]
      .filter(([, address, , type]) => wanted(type, address)).map(([, address, port, type]) => place(type, address, port)))].slice(0, 12);

    async function sample() {
      const record = open;
      if (!record) return;
      const { pc, pairs, data } = record;
      const report = await pc.getStats();
      if (open !== record) return;
      const used = pairInUse(report);
      for (const pair of report.values()) {
        if (pair.type !== 'candidate-pair') continue;
        const [local, remote] = [report.get(pair.localCandidateId), report.get(pair.remoteCandidateId)];
        if (!local || !remote) continue;
        if (local.networkType && local.networkType !== 'unknown') data.net = local.networkType;
        // The browser forgets pairs that failed, and starts over with every search.
        const kept = pairs.get(pair.id) ?? {};
        const next = { local: end(local, true), remote: end(remote), state: pair.state };
        if (pair === used) next.used = true;
        for (const name of counters) next[name] = Math.max(kept[name] ?? 0, pair[name] ?? 0);
        pairs.set(pair.id, next);
      }
      data.mine = offered(pc.localDescription, (type) => type === 'srflx');
      data.theirs = offered(pc.remoteDescription, (type, address) => !isPrivate(address));
      const relayed = throughRelay(report, used);
      if (relayed) record.relayed = true;
      else if (relayed === false && record.relayed) close('direct'); // The moment it leaves the relay.
      else if (relayed === false) open = null; // Direct from the start: nothing to find out.
    }

    function close(result) {
      if (!open) return;
      const { pc, pairs, data } = open;
      open = null;
      // A port that the other side never told is what matters most.
      const weight = (pair) => (pair.remote.startsWith('prflx') ? 2 : 0) + (pair.requestsReceived || pair.used ? 1 : 0);
      data.pairs = [...pairs.values()].sort((a, b) => weight(b) - weight(a)).slice(0, 12);
      if (checked.pc === pc && checked.result) data.check = checked.result;
      data.result = result;
      log.records = [...log.records, data].slice(-20);
      save();
    }

    async function begin(pc, kind) {
      await sample().catch(() => {}); // An old connection may be gone already.
      close(open?.relayed ? 'relay' : 'unconnected');
      open = { pc, pairs: new Map(), relayed: kind === 'search', data: { time: Date.now(), load: log.loads, round: ++log.rounds, kind } };
    }

    async function send() {
      const records = log.records.filter((record) => !record.sent);
      if (sending || !records.length) return;
      sending = true;
      try {
        while (records.length > 1 && JSON.stringify(records).length > 60000) records.pop();
        const response = await nativeFetch('/assist/trace', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: traceID, records: records.map(({ sent, ...record }) => record) }),
        });
        if (response.ok) for (const record of records) record.sent = true;
        save();
      } finally {
        sending = false;
      }
    }

    const quietly = (task) => async (...args) => { try { await task(...args); } catch {} };
    setInterval(quietly(sample), 2000);
    return {
      begin: quietly(begin),
      call: (kind) => { if (open) open.data.kind = kind; },
      send: quietly(send),
      failed: (error) => { if (open) open.data.error = error?.message === 'refused' ? 'refused' : String(error?.name); },
      leave: quietly(() => close(open?.relayed ? 'relay' : 'unconnected')),
      clear() {
        over = true;
        try { sessionStorage.removeItem(key); } catch {}
      },
    };
  })();

  const zh = navigator.language.startsWith('zh');
  const reasons = {
    udp: zh ? '你的网络不支持 UDP' : 'UDP blocked on your network',
    hostUdp: zh ? '对方网络不支持 UDP' : 'UDP blocked on their network',
    strict: zh ? '你的代理或网络限制直连' : 'your network or proxy allows no direct path',
    hostStrict: zh ? '对方网络限制直连' : 'their network allows no direct path',
    none: zh ? '双方网络未能打通' : 'no direct path found',
    unknown: zh ? '未能确认原因' : 'could not tell why',
  };
  // Both sides ask two ports of the server for their public address. No answer: UDP is blocked.
  // Two different ports: the network gives every destination another one, so what a side tells
  // the other about itself is wrong.
  function publicPorts(description) {
    const ports = [...(description?.sdp ?? '').matchAll(/^a=candidate:(?:\S+ ){4}(\S+) (\d+) typ srflx/gm)].map((m) => m[1] + ' ' + m[2]);
    return new Set(ports).size;
  }
  // Our server may see the real address while a proxy sends what goes elsewhere, the other computer
  // included, from another one. So ask a server elsewhere as well, from the same port.
  let checked = {};
  async function checkAddress(check) {
    const pc = new Native({ iceServers: [...ofScheme('stun:'), { urls: otherStun }] });
    try {
      pc.createDataChannel('');
      let refused = false;
      pc.addEventListener('icecandidateerror', ({ url }) => { refused ||= url === otherStun; });
      const addresses = gathered(pc, () => false);
      await pc.setLocalDescription();
      await addresses;
      const seen = new Set((await givenPorts(pc)).map((s) => s.address + ' ' + s.port));
      // The same address twice shows up only once. Then it is the end of the search that says both answered.
      check.result = seen.size > 1 ? 'different' : pc.iceGatheringState === 'complete' && !refused && seen.size ? 'same' : 'none';
    } finally {
      pc.close();
    }
  }
  function whyRelayed(pc) {
    if (relayOnly || pc !== asked.pc) return '';
    const now = Date.now();
    if (checked.pc !== pc || now - checked.at > 15000) {
      checked = { pc, at: now, result: checked.pc === pc ? checked.result : undefined };
      const check = checked;
      checkAddress(check).catch(() => { check.result = 'none'; });
    }
    if (now - asked.at < 12000) return ''; // Still trying.
    const mine = publicPorts(pc.currentLocalDescription);
    const theirs = publicPorts(pc.currentRemoteDescription);
    const why = mine === 0 ? 'udp' : theirs === 0 ? 'hostUdp' : mine > 1 || checked.result === 'different' ? 'strict' : theirs > 1 ? 'hostStrict' :
      checked.result === 'same' ? 'none' : checked.result && 'unknown';
    return why ? ' · ' + reasons[why] : '';
  }

  // A network that gives every destination another port may count them up. The last ones it gave
  // out then tell which one the other computer will see, and that one lets a few hundred in.
  let lastPorts = new Map();
  async function givenPorts(pc, known = new Set()) {
    return [...(await pc.getStats()).values()].filter((s) => s.type === 'local-candidate' && s.candidateType === 'srflx' && !known.has(s.id));
  }
  function nextPorts(given) {
    if (new Set(given.map((s) => s.address + ' ' + s.port)).size < 2) return '';
    const counted = given.filter((s) => {
      const step = s.port - (lastPorts.get(s.url) ?? Infinity);
      return step > 0 && step < 2000;
    });
    for (const s of given) lastPorts.set(s.url, s.port);
    const near = counted.filter((s) => s.address === counted[0].address);
    const span = Math.floor(512 / near.length);
    return near.length ? `a=x-ports:${near[0].address} ` + near.map((s) => `${s.port + 1}-${Math.min(s.port + span, 65535)}`).join() + '\r\n' : '';
  }

  // Often the count is another one for every destination. Then the ports seen elsewhere say nothing
  // about the other computer's, and it has to be found out: that side opens every 126th port, and many
  // short-lived connections from here take the next ones in a row, so that one of them fits. The other
  // side sees which, and opens the ports after it for the picture's connection.
  // All of it at once: a probe that comes to a closed port spoils it on the other side for half a minute.
  const sweep = { first: 1024, step: 126, ports: 512, connections: 144, tries: 3, again: 45000 };
  let swept = { tries: 0, at: 0 };
  const sweepPorts = Array.from({ length: sweep.ports }, (_, i) => sweep.first + i * sweep.step).join();
  let certificate;
  async function probe(answer) {
    const [, ufrag, pwd] = answer.match(/^a=x-probe:(\w+) (\w+)/m);
    const [, address, port] = answer.match(/^a=candidate:(?:\S+ ){4}(\S+) (\d+) typ srflx/m);
    const sdp = ['v=0', 'o=- 1 1 IN IP4 0.0.0.0', 's=-', 't=0 0', 'a=group:BUNDLE 0', 'm=application 9 UDP/DTLS/SCTP webrtc-datachannel',
      'c=IN IP4 0.0.0.0', 'a=mid:0', 'a=ice-ufrag:' + ufrag, 'a=ice-pwd:' + pwd, 'a=fingerprint:sha-256 ' + Array(32).fill('00').join(':'),
      'a=setup:active', 'a=sctp-port:5000', `a=candidate:1 1 udp 2113937151 ${address} ${port} typ host`, 'a=end-of-candidates', ''].join('\r\n');
    certificate ??= await Native.generateCertificate({ name: 'ECDSA', namedCurve: 'P-256' });
    const all = [];
    let timer;
    try {
      return await new Promise((resolve) => {
        timer = setTimeout(resolve, 2500, false);
        for (let i = 0; i < sweep.connections; i++) {
          const pc = new Native({ iceServers: [], certificates: [certificate] });
          all.push(pc);
          pc.createDataChannel('');
          pc.addEventListener('iceconnectionstatechange', () => { if (/^(connected|completed)$/.test(pc.iceConnectionState)) resolve(true); });
          pc.setLocalDescription().then(() => pc.setRemoteDescription({ type: 'answer', sdp })).catch(() => {});
        }
      });
    } finally {
      clearTimeout(timer);
      for (const pc of all) pc.close();
    }
  }
  const pause = (ms) => new Promise((resolve) => { setTimeout(resolve, ms); });

  const nativeFetch = window.fetch.bind(window);
  window.fetch = async (input, init) => {
    // This page is for one computer. Without this it would reconnect to the next one the helper opens.
    if (typeof input === 'string' && input.startsWith('/')) {
      init = { ...init, headers: new Headers(init?.headers) };
      init.headers.set('X-Assist-Page', page);
    }
    const response = await nativeFetch(input, init);
    if (!response.ok || !latest) return response;
    if (input === '/api/offer') {
      const pc = latest;
      asked = { pc, at: Date.now() };
      const { sessionID, iceRestart, files, sdp } = await response.clone().json();
      // The browser drops the lines it does not know from its own copy of the answer.
      session = iceRestart ? { pc, id: sessionID, probes: !!sdp?.includes('a=x-probe:') } : null;
      trace.begin(pc, 'first');
      window.__trFiles?.use(files ? pc : null, async () => await isRelayed(pc) === false);
      return response;
    }
    // The host reports the Tailscale path, which these sessions do not use. Fill in the real one
    // where the web client already shows it.
    if (!/^\/api\/sessions\/[^/]+\/stats$/.test(input)) return response;
    const [record, relayed] = await Promise.all([response.json(), isRelayed(latest)]);
    if (relayed !== undefined) record.networkPath = relayed ? 'peer-relay' + whyRelayed(latest) : 'direct';
    return Response.json(record);
  };

  // A session that had to start on the relay, say behind a proxy or on another network, keeps
  // looking for a direct path: an ICE restart without the relay. The picture stays on the relay
  // until a direct path works, and nothing changes if none does.
  async function findDirect({ pc, id, probes }) {
    if (await isRelayed(pc) !== true || pc.signalingState !== 'stable') return;
    await trace.begin(pc, 'search');
    // The first search goes by the ports seen elsewhere, which is quicker when there is one count for all.
    const able = probes && swept.tries < sweep.tries && Date.now() - swept.at > sweep.again && publicPorts(pc.currentRemoteDescription) === 1;
    const sweeping = able && lastPorts.size > 0;
    const { counted, answer } = await restart(pc, id, sweeping);
    if (able && !sweeping && counted) lastSearch -= 10000;
    if (!sweeping || !counted || !answer.includes('a=x-probe:') || publicPorts({ sdp: answer }) !== 1) return;
    trace.call('sweep');
    swept = { tries: swept.tries + 1, at: Date.now() };
    await pause(1000); // Until the ports are open.
    if (await isRelayed(pc) === false) return;
    if (!await probe(answer)) return;
    trace.call('sweep-hit');
    await pause(500);
    if (await isRelayed(pc) !== false && pc.signalingState === 'stable') await restart(pc, id);
  }

  // sweeping: true opens ports all over the range, false the ones that may come next, undefined none.
  async function restart(pc, id, sweeping) {
    const before = await givenPorts(pc);
    if (!lastPorts.size) lastPorts = new Map(before.map((s) => [s.url, s.port]));
    pc.setConfiguration(configuration(ofScheme('stun:')));
    const offer = await Native.prototype.createOffer.call(pc, { iceRestart: true });
    const addresses = gathered(pc, () => false, true);
    await Native.prototype.setLocalDescription.call(pc, offer);
    try {
      await addresses;
      const given = await givenPorts(pc, new Set(before.map((s) => s.id)));
      const next = nextPorts(given);
      const ports = sweeping === undefined || !next ? '' : sweeping ? `a=x-ports:${given[0].address} ${sweepPorts}\r\n` : next;
      const response = await nativeFetch('/api/sessions/' + encodeURIComponent(id) + '/audio', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ sdp: pc.localDescription.sdp + ports }),
      });
      if (!response.ok) throw new Error('refused');
      const answer = (await response.json()).sdp;
      await pc.setRemoteDescription({ type: 'answer', sdp: answer });
      return { counted: next !== '', answer };
    } catch (error) {
      if (pc.signalingState === 'have-local-offer') await Native.prototype.setLocalDescription.call(pc, { type: 'rollback' });
      throw error;
    }
  }

  let lastSearch = 0;
  function search(wait) {
    const now = Date.now();
    const current = session;
    if (relayOnly || switching || !current || document.hidden || now - lastSearch < wait ||
        current.pc.connectionState !== 'connected') return;
    current.since ??= now;
    // The first attempt is still running. But where every destination sees another port it had none to
    // go by, and guessing the next ones starts here.
    if (now - current.since < (publicPorts(current.pc.currentLocalDescription) > 1 ? 2000 : 12000)) return;
    lastSearch = now;
    // A failed request may work the next time.
    switching = findDirect(current).catch(trace.failed).finally(() => { switching = null; });
  }
  if (Native) {
    setInterval(search, 1000, 15000);
    document.addEventListener('visibilitychange', () => search(5000));
    window.addEventListener('online', () => {
      swept = { tries: 0, at: 0 }; // Maybe another network.
      search(5000);
    });
  }

  // Closing the last page ends the session at once instead of leaving the other computer open.
  window.addEventListener('pagehide', trace.leave);
  window.addEventListener('pagehide', () => navigator.sendBeacon('/assist/leave', JSON.stringify({ page })));
  window.addEventListener('pageshow', (event) => { if (event.persisted) location.reload(); });

  setInterval(async () => {
    try {
      const response = await fetch('/assist/state', { cache: 'no-store' });
      const { state, trace: wanted } = await response.json();
      if (state !== 'active') {
        trace.clear();
        location.replace('/assist/');
      } else if (wanted) {
        trace.send();
      }
    } catch {}
  }, 5000);
})();
