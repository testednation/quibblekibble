// Compute the udf(...) ARC name that the QuibbleKeeper UDF driver will emit
// for a given ISO, using the exact vol_id derivation in udf.cpp probe_volume().
const fs = require('fs');
const iso = process.argv[2] || 'QuibbleKeeper-29706-udf.iso';
const LBS = 2048;
const fd = fs.openSync(iso, 'r');
function sec(n) { const b = Buffer.alloc(LBS); fs.readSync(fd, b, 0, LBS, n * LBS); return b; }
function tag(b) { return { id: b.readUInt16LE(0), serial: b.readUInt16LE(6), loc: b.readUInt32LE(12) }; }

const vds = sec(256).readUInt32LE(20);
let lvd = null;
for (let s = vds; s < vds + 64; s++) {
  const b = sec(s), t = tag(b);
  if (t.id === 0 || t.id === 8) break;
  if (t.id === 6 && !lvd) lvd = { tag: t, lbs: b.readUInt32LE(212), fsdLoc: b.readUInt32LE(252) };
}
if (!lvd) { console.error('no LVD'); process.exit(1); }
const partStart = sec(259).readUInt32LE(188);
const fsdSec = sec(partStart + lvd.fsdLoc);
const fsd = tag(fsdSec);
const rootIcbLba = fsdSec.readUInt32LE(400 + 4);   // FSD root_icb.location

const v0 = (partStart ^ (lvd.lbs << 16)) >>> 0;
const v1 = rootIcbLba >>> 0;                       // root_icb_lba (2)
const v2 = (((lvd.tag.serial << 16) | fsd.serial) >>> 0);
const v3 = (0x55444600 | 256) >>> 0;              // "UDF" | FSD tag
const hex = n => (n >>> 0).toString(16).padStart(8, '0');
const arc = 'udf(' + hex(v0) + hex(v1) + hex(v2) + hex(v3) + ')';

console.log('iso=' + iso);
console.log('partStart=' + partStart + ' lbs=' + lvd.lbs +
            ' lvdSerial=0x' + lvd.tag.serial.toString(16) +
            ' fsdSerial=0x' + fsd.serial.toString(16));
console.log('vol_id=' + [v0, v1, v2, v3].map(hex).join(' '));
console.log('ARCNAME_LEN=' + arc.length);
console.log('ARCNAME=' + arc);
