// Runs before the TailRemote web client on assist pages: adds STUN/TURN and makes the
// offer carry its candidates, because the host sits behind a NAT and cannot be dialed first.
(() => {
  const { iceServers, relayOnly } = window.__trAssist;
  const Native = window.RTCPeerConnection;
  if (Native) {
    window.RTCPeerConnection = class extends Native {
      constructor(config = {}) {
        // One transport for everything. Otherwise each track gathers its own addresses, only the
        // first track's are used, and the host may be given ones that nobody listens on.
        super({ ...config, iceServers, iceTransportPolicy: relayOnly ? 'relay' : 'all', bundlePolicy: 'max-bundle' });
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

  setInterval(async () => {
    try {
      const response = await fetch('/assist/state', { cache: 'no-store' });
      const { state } = await response.json();
      if (state !== 'active') location.replace('/assist/');
    } catch {}
  }, 5000);
})();
