// Host-side check of the app's core through adb forward, with the client the Electron app uses (Node 22+).
// Connects, takes a frame, sends a touch, waits for a newer frame and writes it as a PNG.
//   adb forward tcp:7341 tcp:7341
//   TOKEN=$(adb shell run-as org.purplish.app cat files/api.token)
//   node apprt/android/test/check.mjs "ws://127.0.0.1:7341/?token=$TOKEN" [--tap x,y] [--swipe x0,y0,x1,y1]
//        [--png out.png] [--lit <seconds>] [--home] [--hold power,4000] [--before out.png] [--quit]
//   --lit: first wait until most of the screen is lit (a boot), at most that long.
//   --wake: with --lit, press Home while the screen is dark (iOS lets the lock screen sleep), and take any picture
//           that is more than a boot logo: the charging lock screen is mostly black.
//   --home: then press Home (wakes a sleeping screen). --hold: then hold a button for that many milliseconds.
//   --before: a PNG taken before the tap or swipe.
//   Unlocking an iPhone 5 (640x1136): --home --swipe 115,1039,600,1039
import fs from 'node:fs';
import zlib from 'node:zlib';
import { PurplishClient } from '../../electron/src/client.js';

const [url, ...rest] = process.argv.slice(2);
const opt = (name) => { const i = rest.indexOf(name); return i < 0 ? null : rest[i + 1]; };
if (!url) { console.error('usage: check.mjs <ws url> [--tap x,y] [--swipe x0,y0,x1,y1] [--png f] [--lit s] [--quit]'); process.exit(2); }

const fail = (why) => { console.error('FAIL:', why); process.exit(1); };
const within = (p, ms, what) => Promise.race([p, new Promise((_, rej) => setTimeout(() => rej(new Error('timeout: ' + what)), ms))]);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function png(file, rgba, w, h) {
  const rows = Buffer.alloc(h * (w * 4 + 1));
  for (let y = 0; y < h; y++) Buffer.from(rgba.buffer, y * w * 4, w * 4).copy(rows, y * (w * 4 + 1) + 1);
  const chunk = (type, data) => {
    const b = Buffer.alloc(12 + data.length);
    b.writeUInt32BE(data.length);
    b.write(type, 4);
    data.copy(b, 8);
    b.writeUInt32BE(zlib.crc32(b.subarray(4, 8 + data.length)), 8 + data.length);
    return b;
  };
  const head = Buffer.alloc(13);
  head.writeUInt32BE(w, 0);
  head.writeUInt32BE(h, 4);
  head.set([8, 6, 0, 0, 0], 8);
  fs.writeFileSync(file, Buffer.concat([Buffer.from('89504e470d0a1a0a', 'hex'), chunk('IHDR', head),
    chunk('IDAT', zlib.deflateSync(rows)), chunk('IEND', Buffer.alloc(0))]));
}

try {
  const c = new PurplishClient(url, { reconnect: false, maxFps: 10 });
  c.on('exit', (m) => console.log('exit:', m.code, m.reason));
  const hello = await within(c.ready, 10000, 'hello');
  console.log(`hello: ${hello.width}x${hello.height} scale ${hello.scale} profile ${hello.profile}`);
  let frames = 0;
  c.on('frame', () => frames++);
  const nextFrame = (ms, what) => within(new Promise((res) => { const off = c.on('frame', () => { off(); res(); }); }), ms, what);
  await nextFrame(30000, 'first frame');

  if (opt('--lit')) {
    const lit = () => {
      let n = 0, on = 0;
      for (let i = 0; i < c.pixels.length; i += 4 * 97, n++) if (c.pixels[i] + c.pixels[i + 1] + c.pixels[i + 2] > 30) on++;
      return on > n * (rest.includes('--wake') ? 0.05 : 0.3);
    };
    const t0 = Date.now();
    let pressed = 0;
    while (!lit()) {
      if (rest.includes('--wake') && Date.now() - pressed > 8000) { await c.press('home'); pressed = Date.now(); }
      if (Date.now() - t0 > Number(opt('--lit')) * 1000) fail('screen not lit');
      await sleep(500);
    }
    console.log(`lit after ${((Date.now() - t0) / 1000).toFixed(1)} s`);
    await sleep(1500);
  }
  if (rest.includes('--home')) {
    await c.press('home');
    await sleep(1500);
  }
  const hold = opt('--hold');
  if (hold) {
    const [name, ms] = hold.split(',');
    await c.press(name, Number(ms));
    await sleep(2000);
  }
  if (opt('--before')) png(opt('--before'), c.pixels, c.width, c.height);
  const at = (x, y) => Array.from(c.pixels.subarray((y * c.width + x) * 4, (y * c.width + x) * 4 + 3)).join(',');
  const tap = opt('--tap'), swipe = opt('--swipe');
  if (tap) {
    const [x, y] = tap.split(',').map(Number);
    const before = at(x, y);
    await c.tap(x, y);
    await sleep(1000);
    console.log(`tap ${x},${y}: pixel there ${before} -> ${at(x, y)}`);
  }
  if (swipe) {
    const [x0, y0, x1, y1] = swipe.split(',').map(Number);
    await c.swipe(x0, y0, x1, y1);
    await sleep(2000);
    console.log('swiped');
  }
  if (opt('--png')) png(opt('--png'), c.pixels, c.width, c.height);
  console.log(`ok: ${frames} frames`);
  if (rest.includes('--quit')) {
    c._send({ op: 'quit' });
    await sleep(1500);
  }
  c.close();
  process.exit(0);
} catch (e) {
  fail(e.message);
}
