// The browser of the tests. It plays to a made-up speaker: coreaudiod on a Mac may keep serving a
// browser that is long gone, which costs a tenth of a core each and gigabytes until it restarts.
import { chromium } from 'playwright';
import { execFileSync } from 'node:child_process';

export const launch = ({ args = [], ...options }) =>
  chromium.launch({ ...options, args: ['--autoplay-policy=no-user-gesture-required', '--disable-audio-output', ...args] });

// Call it while sound plays, before the browser closes.
export function checkSpeaker() {
  if (process.platform !== 'darwin') return;
  const parents = new Map(execFileSync('ps', ['-axo', 'pid=,ppid='], { encoding: 'utf8' }).trim().split('\n').map((l) => l.trim().split(/\s+/).map(Number)));
  const ours = (pid) => { while (pid > 1 && pid !== process.pid) pid = parents.get(pid); return pid === process.pid; };
  const held = execFileSync('pmset', ['-g', 'assertions'], { encoding: 'utf8' }).matchAll(/Created for PID: (\d+)\.\s+Resources: audio-out/g);
  const pids = [...held].map((m) => Number(m[1])).filter(ours);
  if (pids.length) throw new Error(`the test browser uses the real speaker: ${pids}`);
}
