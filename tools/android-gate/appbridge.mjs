// One connection to the core running inside the app (through adb forward), for appboot.py: writes the screen as
// <dir>/frame-<n>-<seconds since the core's process started>s.png once a second, and takes commands on stdin,
// one a line: "button home", "swipe x0 y0 x1 y1 ms", "tap x y". Ends when stdin does.
//   node appbridge.mjs <ws url with token> <dir> <process age at start, s>
import fs from 'node:fs';
import path from 'node:path';
import readline from 'node:readline';
import zlib from 'node:zlib';
import { PurplishClient } from '../../apprt/electron/src/client.js';

const [url, dir, age] = process.argv.slice(2);
const started = Date.now();
const fail = (why) => { console.log('bridge: ' + why); process.exit(1); };

function png(rgba, w, h) {
  const rows = Buffer.alloc(h * (w * 4 + 1));
  for (let y = 0; y < h; y++) Buffer.from(rgba.buffer, rgba.byteOffset + y * w * 4, w * 4).copy(rows, y * (w * 4 + 1) + 1);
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
  return Buffer.concat([Buffer.from('89504e470d0a1a0a', 'hex'), chunk('IHDR', head),
    chunk('IDAT', zlib.deflateSync(rows, { level: 1 })), chunk('IEND', Buffer.alloc(0))]);
}

const c = new PurplishClient(url, { reconnect: false, maxFps: 5 });
let have = false, n = 0;
c.on('frame', () => { have = true; });
c.on('exit', (m) => fail('the core exited: ' + m.code + ' ' + m.reason));
c.on('disconnect', () => fail('disconnected'));
const timer = setTimeout(() => fail('no answer from the API'), 30000);
await c.ready;
clearTimeout(timer);
console.log('connected');

setInterval(() => {
  if (!have) return;
  const at = (Number(age) + (Date.now() - started) / 1000).toFixed(1);
  const file = path.join(dir, `frame-${String(++n).padStart(4, '0')}-${at}s.png`);
  fs.writeFileSync(file + '.part', png(c.pixels, c.width, c.height));
  fs.renameSync(file + '.part', file);   // appboot.py only sees whole files
}, 1000);

let queue = Promise.resolve();
readline.createInterface({ input: process.stdin })
  .on('line', (line) => {
    const [op, ...a] = line.split(' ');
    queue = queue.then(() => {
      if (op === 'button') return c.press(a[0], 100);
      if (op === 'swipe') return c.swipe(...a.map(Number));
      if (op === 'tap') return c.tap(Number(a[0]), Number(a[1]));
      return fail('unknown command ' + line);
    });
  })
  .on('close', () => { c.close(); process.exit(0); });
