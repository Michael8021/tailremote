// Runs before the TailRemote web client on assist pages: adds STUN/TURN and makes the
// offer carry its candidates, because the host sits behind a NAT and cannot be dialed first.
(() => {
  const { iceServers, relayOnly, page } = window.__trAssist;
  const Native = window.RTCPeerConnection;
  let latest = null;
  if (Native) {
    window.RTCPeerConnection = class extends Native {
      constructor(config = {}) {
        // One transport for everything. Otherwise each track gathers its own addresses, only the
        // first track's are used, and the host may be given ones that nobody listens on.
        super({ ...config, iceServers, iceTransportPolicy: relayOnly ? 'relay' : 'all', bundlePolicy: 'max-bundle' });
        latest = this;
      }

      async setLocalDescription(...args) {
        await super.setLocalDescription(...args);
        if (this.iceGatheringState === 'complete') return;
        await new Promise((resolve) => {
          const seen = new Set();
          const done = () => {
            clearTimeout(timer);
            this.removeEventListener('icecandidate', check);
            resolve();
          };
          const check = ({ candidate }) => {
            if (candidate) seen.add(candidate.type);
            if (!candidate || (seen.has('relay') && (relayOnly || seen.has('srflx')))) done();
          };
          const timer = setTimeout(done, 4000);
          this.addEventListener('icecandidate', check);
        });
      }
    };
  }

  // The host reports the Tailscale path, which these sessions do not use. Fill in the real one
  // where the web client already shows it.
  const nativeFetch = window.fetch.bind(window);
  window.fetch = async (input, init) => {
    const response = await nativeFetch(input, init);
    if (!response.ok || !latest || !/^\/api\/sessions\/[^/]+\/stats$/.test(input)) return response;
    const [record, report] = await Promise.all([response.json(), latest.getStats()]);
    const pair = [...report.values()].find((s) => s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded');
    if (pair) {
      const relayed = [pair.localCandidateId, pair.remoteCandidateId].some((id) => report.get(id)?.candidateType === 'relay');
      record.networkPath = relayed ? 'peer-relay' : 'direct';
    }
    return Response.json(record);
  };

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
