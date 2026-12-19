#!/usr/bin/env node
// LubanCode Studio Tauri 壳图标生成器（改编自 examples/shells/tauri/icons/make_icons.js）。
// 零网络零依赖：使用 Node 内置 zlib 手工编码 RGBA PNG 与 BMP 内嵌 ICO。
// 图案沿用三横三竖交叠的鲁班锁九宫投影，适配 Studio 深色底与高分屏图标。
// 运行：`node apps/desktop/src-tauri/icons/make_icons.js`
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import zlib from 'node:zlib';

const __dirname = path.dirname(fileURLToPath(import.meta.url));

// ---------------------------------------------------------------------------
// PNG (RGBA, 8-bit, non-interlaced)
// ---------------------------------------------------------------------------

const CRC_TABLE = (() => {
  const table = new Int32Array(256);
  for (let n = 0; n < 256; ++n) {
    let c = n;
    for (let k = 0; k < 8; ++k) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    table[n] = c;
  }
  return table;
})();

function crc32(buf) {
  let c = 0xffffffff;
  for (let i = 0; i < buf.length; ++i) {
    c = CRC_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

function chunk(type, data) {
  const out = Buffer.alloc(8 + data.length + 4);
  out.writeUInt32BE(data.length, 0);
  out.write(type, 4, 'ascii');
  data.copy(out, 8);
  out.writeUInt32BE(crc32(out.subarray(4, 8 + data.length)), 8 + data.length);
  return out;
}

function encodePng(width, height, rgba) {
  const raw = Buffer.alloc(height * (1 + width * 4));
  for (let y = 0; y < height; ++y) {
    const rowStart = y * (1 + width * 4);
    raw[rowStart] = 0; // filter: none
    rgba.copy(raw, rowStart + 1, y * width * 4, (y + 1) * width * 4);
  }
  const ihdr = Buffer.alloc(13);
  ihdr.writeUInt32BE(width, 0);
  ihdr.writeUInt32BE(height, 4);
  ihdr[8] = 8; // bit depth
  ihdr[9] = 6; // color type: RGBA
  ihdr[10] = 0;
  ihdr[11] = 0;
  ihdr[12] = 0;
  return Buffer.concat([
    Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]),
    chunk('IHDR', ihdr),
    chunk('IDAT', zlib.deflateSync(raw, { level: 9 })),
    chunk('IEND', Buffer.alloc(0)),
  ]);
}

// ---------------------------------------------------------------------------
// ICO: BMP entries (32-bit BGRA + AND mask)
// ---------------------------------------------------------------------------

function bmpEntry(size, rgbaGetter) {
  const pixels = Buffer.alloc(size * size * 4);
  for (let y = 0; y < size; ++y) {
    for (let x = 0; x < size; ++x) {
      const [r, g, b, a] = rgbaGetter(x, y);
      const flipped = size - 1 - y; // BMP is bottom-up
      const at = (flipped * size + x) * 4;
      pixels[at] = b;
      pixels[at + 1] = g;
      pixels[at + 2] = r;
      pixels[at + 3] = a;
    }
  }
  const maskStride = Math.ceil(size / 32) * 4;
  const mask = Buffer.alloc(maskStride * size, 0);
  const header = Buffer.alloc(40);
  header.writeUInt32LE(40, 0);
  header.writeInt32LE(size, 4);
  header.writeInt32LE(size * 2, 8); // doubled height: XOR + AND
  header.writeUInt16LE(1, 12);
  header.writeUInt16LE(32, 14);
  header.writeUInt32LE(pixels.length + mask.length, 20);
  return { data: Buffer.concat([header, pixels, mask]), size };
}

function encodeIco(entries) {
  const head = Buffer.alloc(6);
  head.writeUInt16LE(0, 0);
  head.writeUInt16LE(1, 2); // type: icon
  head.writeUInt16LE(entries.length, 4);
  const directory = Buffer.alloc(entries.length * 16);
  let offset = 6 + directory.length;
  entries.forEach((entry, i) => {
    const at = i * 16;
    directory.writeUInt8(entry.size >= 256 ? 0 : entry.size, at);
    directory.writeUInt8(entry.size >= 256 ? 0 : entry.size, at + 1);
    directory.writeUInt8(0, at + 2);
    directory.writeUInt8(0, at + 3);
    directory.writeUInt16LE(1, at + 4); // planes
    directory.writeUInt16LE(32, at + 6); // bpp
    directory.writeUInt32LE(entry.data.length, at + 8);
    directory.writeUInt32LE(offset, at + 12);
    offset += entry.data.length;
  });
  return Buffer.concat([head, directory, ...entries.map((e) => e.data)]);
}

// ---------------------------------------------------------------------------
// 图案：鲁班锁九宫投影（圆角深色底板 + 编织绿/蓝榫卯条）
// ---------------------------------------------------------------------------

const BG = [24, 28, 34, 255];
const PANEL = [34, 40, 48, 255];
const BAR_H = [46, 125, 50, 255];   // 横条：绿
const BAR_V = [26, 120, 180, 255];  // 竖条：蓝
const ACCENT = [56, 189, 248, 255]; // 高光边点缀
const BANDS = [[0.14, 0.34], [0.40, 0.60], [0.66, 0.86]];

function insideRoundedRect(u, v, margin, radius) {
  const min = margin;
  const max = 1 - margin;
  if (u < min || u > max || v < min || v > max) {
    return false;
  }
  const dx = Math.max(min + radius - u, 0, u - (max - radius));
  const dy = Math.max(min + radius - v, 0, v - (max - radius));
  return dx * dx + dy * dy <= radius * radius;
}

function pixel(u, v) {
  if (!insideRoundedRect(u, v, 0.02, 0.16)) {
    return [0, 0, 0, 0];
  }
  if (!insideRoundedRect(u, v, 0.07, 0.12)) {
    return BG;
  }
  let h = -1;
  let vbar = -1;
  BANDS.forEach((band, i) => {
    if (u >= band[0] && u < band[1]) { h = i; }
    if (v >= band[0] && v < band[1]) { vbar = i; }
  });
  if (h < 0 || vbar < 0) {
    return PANEL;
  }
  // 中心榫卯点加一点亮蓝高光，便于在任务栏/托盘小尺寸下快速辨识 Studio
  if (h === 1 && vbar === 1 && u >= 0.46 && u < 0.54 && v >= 0.46 && v < 0.54) {
    return ACCENT;
  }
  // 编织规则：对角交点横条在上，其余竖条在上
  return h === vbar ? BAR_H : BAR_V;
}

function rgbaFor(size) {
  const buf = Buffer.alloc(size * size * 4);
  for (let y = 0; y < size; ++y) {
    for (let x = 0; x < size; ++x) {
      const c = pixel((x + 0.5) / size, (y + 0.5) / size);
      const offset = (y * size + x) * 4;
      buf[offset] = c[0];
      buf[offset + 1] = c[1];
      buf[offset + 2] = c[2];
      buf[offset + 3] = c[3];
    }
  }
  return buf;
}

function pixelAt(size) {
  return (x, y) => pixel((x + 0.5) / size, (y + 0.5) / size);
}

const outDir = __dirname;
fs.writeFileSync(path.join(outDir, '32x32.png'), encodePng(32, 32, rgbaFor(32)));
fs.writeFileSync(path.join(outDir, '128x128.png'), encodePng(128, 128, rgbaFor(128)));
fs.writeFileSync(path.join(outDir, '128x128@2x.png'), encodePng(256, 256, rgbaFor(256)));
fs.writeFileSync(path.join(outDir, 'icon.png'), encodePng(512, 512, rgbaFor(512)));
fs.writeFileSync(
  path.join(outDir, 'icon.ico'),
  encodeIco([
    bmpEntry(16, pixelAt(16)),
    bmpEntry(32, pixelAt(32)),
    bmpEntry(48, pixelAt(48)),
    bmpEntry(64, pixelAt(64)),
  ])
);
console.log('icons generated: 32x32.png, 128x128.png, 128x128@2x.png, icon.png, icon.ico');
