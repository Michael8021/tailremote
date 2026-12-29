// Runs before the TailRemote web client on assist pages: adds STUN/TURN and makes the
// offer carry its candidates, because the host sits behind a NAT and cannot be dialed first.
(() => {
  const { iceServers, relayOnly, page } = window.__trAssist;
  const Native = window.RTCPeerConnection;
  const ofScheme = (scheme) => iceServers.map((server) => ({ ...server, urls: [server.urls].flat().filter((url) => url.startsWith(scheme)) }))
    .filter((server) => server.urls.length);
  let latest = null;
  let session = null;
  let switching = null;
  let asked = {};

  // One transport for everything. Otherwise each track gathers its own addresses, only the
  // first track's are used, and the host may be given ones that nobody listens on.
  const configuration = (servers) => ({ iceServers: servers, iceTransportPolicy: relayOnly ? 'relay' : 'all', bundlePolicy: 'max-bundle' });

  const gathered = (pc, enough) => new Promise((resolve) => {
    if (pc.iceGatheringState === 'complete') return resolve();
    const seen = new Set();
    const done = () => {
      clearTimeout(timer);
      pc.removeEventListener('icecandidate', check);
      resolve();
    };
    const check = ({ candidate }) => {
      if (candidate) seen.add(candidate.type);
      if (!candidate || enough(seen)) done();
    };
    const timer = setTimeout(done, 4000);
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

  async function isRelayed(pc) {
    const report = await pc.getStats();
    const all = [...report.values()];
    const pair = report.get(all.find((s) => s.type === 'transport')?.selectedCandidatePairId) ??
      all.find((s) => s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded');
    return pair && [pair.localCandidateId, pair.remoteCandidateId].some((id) => report.get(id)?.candidateType === 'relay');
  }

  const zh = navigator.language.startsWith('zh');
  const reasons = {
    udp: zh ? '你的网络不支持 UDP' : 'UDP blocked on your network',
    hostUdp: zh ? '对方网络不支持 UDP' : 'UDP blocked on their network',
    strict: zh ? '你的网络或代理限制直连' : 'your network or proxy allows no direct path',
    hostStrict: zh ? '对方网络限制直连' : 'their network allows no direct path',
    none: zh ? '双方网络未能打通' : 'no direct path found',
  };
  // Both sides ask two ports of the server for their public address. No answer: UDP is blocked.
  // Two different ports: the network gives every destination another one, so what a side tells
  // the other about itself is wrong.
  function publicPorts(description) {
    const ports = [...(description?.sdp ?? '').matchAll(/^a=candidate:(?:\S+ ){4}(\S+) (\d+) typ srflx/gm)].map((m) => m[1] + ' ' + m[2]);
    return new Set(ports).size;
  }
  function whyRelayed(pc) {
    if (relayOnly || pc !== asked.pc || Date.now() - asked.at < 12000) return ''; // Still trying.
    const mine = publicPorts(pc.currentLocalDescription);
    const theirs = publicPorts(pc.currentRemoteDescription);
    return ' · ' + reasons[mine === 0 ? 'udp' : theirs === 0 ? 'hostUdp' : mine > 1 ? 'strict' : theirs > 1 ? 'hostStrict' : 'none'];
  }

  const nativeFetch = window.fetch.bind(window);
  window.fetch = async (input, init) => {
    const response = await nativeFetch(input, init);
    if (!response.ok || !latest) return response;
    if (input === '/api/offer') {
      const pc = latest;
      asked = { pc, at: Date.now() };
      const { sessionID, iceRestart } = await response.clone().json();
      session = iceRestart ? { pc, id: sessionID } : null;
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
  async function findDirect({ pc, id }) {
    if (await isRelayed(pc) !== true || pc.signalingState !== 'stable') return;
    pc.setConfiguration(configuration(ofScheme('stun:')));
    const offer = await Native.prototype.createOffer.call(pc, { iceRestart: true });
    await Native.prototype.setLocalDescription.call(pc, offer);
    try {
      await gathered(pc, (seen) => seen.has('srflx'));
      const response = await nativeFetch('/api/sessions/' + encodeURIComponent(id) + '/audio', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ sdp: pc.localDescription.sdp }),
      });
      if (!response.ok) throw new Error('refused');
      await pc.setRemoteDescription({ type: 'answer', sdp: (await response.json()).sdp });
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
    if (now - current.since < 12000) return; // The first attempt is still running.
    lastSearch = now;
    switching = findDirect(current).catch(() => { if (session === current) session = null; })
      .finally(() => { switching = null; });
  }
  if (Native) {
    setInterval(search, 1000, 15000);
    document.addEventListener('visibilitychange', () => search(5000));
    window.addEventListener('online', () => search(5000));
  }

  // Closing the last page ends the session at once instead of leaving the other computer open.
  window.addEventListener('pagehide', () => navigator.sendBeacon('/assist/leave', JSON.stringify({ page })));
  window.addEventListener('pageshow', (event) => { if (event.persisted) location.reload(); });

  setInterval(async () => {
    try {
      const response = await fetch('/assist/state', { cache: 'no-store' });
      const { state } = await response.json();
      if (state !== 'active') location.replace('/assist/');
    } catch {}
  }, 5000);
})();
