// Screens that come and go on a PC while somebody watches it, in a real browser. Windows, as administrator:
//   node screens.mjs <TailRemote.exe>
// The page must follow by itself: from the screen of the PC to a virtual one, to its next size, and back.
import { spawn, spawnSync } from 'node:child_process';
import { readFileSync } from 'node:fs';
import { networkInterfaces } from 'node:os';
import { join } from 'node:path';
import { launch } from './browser.mjs';

const port = 18795;
const local = 'http://127.0.0.1:17581';
const lan = Object.values(networkInterfaces()).flat().find((a) => a.family === 'IPv4' && !a.internal && /^(10|172|192)\./.test(a.address)).address;

async function until(check, what, ms) {
  const from = Date.now();
  for (;;) {
    const found = await check().catch(() => null);
    if (found) {
      console.log(`${what}: ${((Date.now() - from) / 1000).toFixed(1)} s`);
      return found;
    }
    if (Date.now() - from > ms) throw new Error(`Timed out: ${what}`);
    await new Promise((r) => setTimeout(r, 200));
  }
}
async function api(path, body) {
  const key = readFileSync(join(process.env.ProgramData, 'TailRemote', 'local.key'), 'utf8').trim();
  const response = await fetch(local + path, { method: body ? 'POST' : 'GET', body: body && JSON.stringify(body),
    headers: { 'X-TailRemote-Local': key, Origin: local, 'Content-Type': 'application/json' } });
  if (!response.ok) throw new Error(`${path} ${response.status} ${await response.text()}`);
  return response.json();
}
function power(on) {
  const command = on ? 'Get-PnpDevice -Class Display | Where-Object { $_.HardwareID -notcontains "Root\\MttVDD" } | Enable-PnpDevice -Confirm:$false'
    : 'Get-PnpDevice -Class Display -Status OK | Where-Object { $_.HardwareID -notcontains "Root\\MttVDD" } | Disable-PnpDevice -Confirm:$false';
  const run = spawnSync('pwsh', ['-NoProfile', '-Command', command], { encoding: 'utf8' });
  if (run.status) throw new Error(run.stderr);
}

const host = spawn(process.argv[2], ['--tray'], { stdio: 'ignore' });
let browser, page;
try {
  await until(() => api('/api/status'), 'the app to answer', 30000);
  const { token } = await api('/api/direct', { enabled: true, port });
  browser = await launch({ channel: 'msedge' });
  page = await (await browser.newContext({ viewport: { width: 1000, height: 640 } })).newPage();
  page.on('console', (m) => console.log('page:', m.text().slice(0, 300)));
  await page.addInitScript(() => {
    const count = (_, frame) => { window.__frames = (window.__frames ?? 0) + 1; window.__size = [frame.width, frame.height]; document.querySelector('#screen').requestVideoFrameCallback(count); };
    addEventListener('DOMContentLoaded', () => document.querySelector('#screen').requestVideoFrameCallback(count));
  });
  // Moving frames of the only screen there is, of the kind asked for, with nothing in front of them. Without a graphics
  // card the picture is smaller than the screen, so only its shape can be compared.
  const watching = async (virtual, size) => {
    const { displays } = await api('/api/status');
    if (displays.length !== 1 || displays[0].isVirtual !== virtual || !displays[0].primary) return false;
    if (size && size !== `${displays[0].pixelWidth}x${displays[0].pixelHeight}`) return false;
    if (!(await page.url()).includes(`/display/${displays[0].id}`)) return false;
    const before = await page.evaluate(() => { window.__size = [0, 1]; return window.__frames ?? 0; });
    await page.waitForTimeout(1500);
    const now = await page.evaluate(() => ({ frames: window.__frames ?? 0, size: window.__size, covered: !document.querySelector('#connection').hidden }));
    return now.frames > before && !now.covered && Math.abs(now.size[0] / now.size[1] - displays[0].pixelWidth / displays[0].pixelHeight) < 0.02 && { ...now, id: displays[0].id, screen: `${displays[0].pixelWidth}x${displays[0].pixelHeight}` };
  };
  await page.goto(`http://${lan}:${port}/T/${token}`);
  console.log(await until(() => watching(false), 'the picture of the PC', 40000));
  power(false);
  const added = await until(() => watching(true, '1000x640'), 'the virtual screen after the only one went', 90000);
  console.log(added);
  // As a viewer of another size does. The driver may restart for it, which must not leave another screen.
  const size = await api(`/api/displays/${added.id}/mode`, { width: 1720, height: 1010, hiDPI: false });
  if (size.pixelWidth !== 1720) throw new Error(`Not the new size: ${JSON.stringify(size)}`);
  console.log(await until(() => watching(true, '1720x1010'), 'the new size', 60000));
  power(true);
  console.log(await until(() => watching(false), 'the PC again after its screen came back', 60000));
  // Without anybody watching when it goes, and back once more.
  await page.goto('about:blank');
  power(false);
  await new Promise((r) => setTimeout(r, 5000));
  await page.goto(`http://${lan}:${port}/`);
  console.log(await until(() => watching(true, '1000x640'), 'the virtual screen for a new viewer', 60000));
  await new Promise((r) => setTimeout(r, 12000)); // Longer than the app takes to tidy up.
  console.log(await until(() => watching(true, '1000x640'), 'still the same', 5000));
  power(true);
  console.log(await until(() => watching(false), 'the PC again', 60000));
  console.log('PASS');
} catch (error) {
  console.error('FAIL', error.message);
  console.error(page?.url(), await page?.evaluate(() => ({ text: document.querySelector('#connection')?.innerText, frames: window.__frames, size: window.__size })).catch(() => null));
  console.error(JSON.stringify((await api('/api/status').catch((e) => ({ displays: String(e) })))));
  process.exitCode = 1;
} finally {
  power(true);
  await browser?.close();
  host.kill();
}
