// Minimal FAT16 image builder for an EFI System Partition payload.
// Writes a raw .img file only; does not touch any physical or virtual disk.
// Usage: node make-fatimg.js <out.img> <src-dir> [totalBytes]
'use strict';
const fs = require('fs');
const path = require('path');

const outPath = process.argv[2];
const srcDir = process.argv[3];
if (!outPath || !srcDir) {
  console.error('usage: node make-fatimg.js <out.img> <src-dir> [totalBytes]');
  process.exit(1);
}

const SECTOR = 512;
const SPClus = 4;            // 4 sectors/cluster = 2048 bytes
const FAT_COPIES = 2;
const RESERVED = 1;
const ROOT_ENTRIES = 512;    // 512 * 32 = 16384 bytes = 8 clusters
const MEDIA = 0xF8;

function shortName(name) {
  const dot = name.lastIndexOf('.');
  const base = dot < 0 ? name : name.slice(0, dot);
  const ext = dot < 0 ? '' : name.slice(dot + 1);
  const b = base.replace(/[^A-Za-z0-9_~1-9-]/g, '_').toUpperCase().slice(0, 8).padEnd(8, ' ');
  const e = ext.replace(/[^A-Za-z0-9]/g, '_').toUpperCase().slice(0, 3).padEnd(3, ' ');
  return { base: b, ext: e };
}

function collect(dir) {
  const nodes = [];
  for (const name of fs.readdirSync(dir).sort()) {
    const full = path.join(dir, name);
    const st = fs.statSync(full);
    if (st.isDirectory()) {
      nodes.push({ dir: true, name: name.toUpperCase(), short: shortName(name), children: collect(full), cluster: 0, parent: null });
    } else {
      nodes.push({ dir: false, name: name.toUpperCase(), short: shortName(name), data: fs.readFileSync(full), cluster: 0, parent: null });
    }
  }
  for (const n of nodes) if (n.dir) for (const c of n.children) c.parent = n;
  return nodes;
}

const tree = collect(srcDir);
const allDirs = [];
const allFiles = [];
(function walk(nodes) {
  for (const n of nodes) {
    if (n.dir) { allDirs.push(n); walk(n.children); }
    else allFiles.push(n);
  }
})(tree);

// Size the image
const clusSize = SECTOR * SPClus;
const payloadClusters = allFiles.reduce((s, f) => s + Math.max(1, Math.ceil(f.data.length / clusSize)), 0);
const dirClusters = allDirs.length; // at least one cluster per subdir (root uses fixed area)
let totalBytes = Number(process.argv[4]) || 0;
if (!totalBytes) {
  totalBytes = (RESERVED + 2 + ROOT_ENTRIES * 32 / SECTOR + payloadClusters + dirClusters + 64) * SECTOR;
}
const totalSectors = Math.ceil(totalBytes / SECTOR);
const fatSectors = Math.ceil((Math.ceil(totalSectors / SPClus) + 2) * 2 / SECTOR);
const rootStart = RESERVED + FAT_COPIES * fatSectors;
const dataStart = rootStart + ROOT_ENTRIES * 32 / SECTOR;
const clusterCount = Math.floor((totalSectors - dataStart) / SPClus);
if (clusterCount < 4085 || clusterCount > 65524) {
  console.error(`cluster count ${clusterCount} out of FAT16 range; pass a larger size`);
  process.exit(1);
}

const img = Buffer.alloc(totalSectors * SECTOR, 0);
const fat = Buffer.alloc(fatSectors * SECTOR, 0);
fat.writeUInt8(MEDIA, 0);
fat.writeUInt8(0xFF, 1);
fat.writeUInt16LE(0xFFFF, 2); // cluster 0
fat.writeUInt16LE(0xFFFF, 4); // cluster 1 (EOC)

let nextCluster = 2;
function allocCluster() {
  if (nextCluster > clusterCount) throw new Error('out of clusters');
  return nextCluster++;
}
function setFAT(c, v) { fat.writeUInt16LE(v & 0xFFFF, c * 2); }
function writeCluster(c, buf) {
  const off = (dataStart + (c - 2) * SPClus) * SECTOR;
  buf.copy(img, off, 0, Math.min(buf.length, clusSize));
}
// Write buf into an already-allocated first cluster, allocating further clusters as needed.
function writeChain(first, buf) {
  const n = Math.max(1, Math.ceil(buf.length / clusSize));
  let c = first;
  for (let i = 0; i < n; i++) {
    writeCluster(c, buf.slice(i * clusSize, (i + 1) * clusSize));
    if (i < n - 1) {
      const nx = allocCluster();
      setFAT(c, nx);
      c = nx;
    } else {
      setFAT(c, 0xFFFF);
    }
  }
}

// BPB
const bs = img;
bs.writeUInt8(0xEB, 0); bs.writeUInt8(0x3C, 1); bs.writeUInt8(0x90, 2);
bs.write('MSWIN4.1', 3, 8, 'ascii');
bs.writeUInt16LE(SECTOR, 11);
bs.writeUInt8(SPClus, 13);
bs.writeUInt16LE(RESERVED, 14);
bs.writeUInt8(FAT_COPIES, 16);
bs.writeUInt16LE(ROOT_ENTRIES, 17);
bs.writeUInt16LE(totalSectors <= 0xFFFF ? totalSectors : 0, 19);
bs.writeUInt8(MEDIA, 21);
bs.writeUInt16LE(fatSectors, 22);
bs.writeUInt16LE(32, 24); bs.writeUInt16LE(64, 26);
bs.writeUInt32LE(0, 28);
bs.writeUInt32LE(totalSectors > 0xFFFF ? totalSectors : 0, 32);
bs.writeUInt8(0x80, 36); bs.writeUInt8(0x00, 37); bs.writeUInt8(0x29, 38);
bs.writeUInt32LE(0x12345678, 39);
bs.write('EFI       ', 43, 11, 'ascii');
bs.write('FAT16   ', 54, 8, 'ascii');
bs.writeUInt16LE(0xAA55, 510);

function dirent(nameBase, nameExt, attr, cluster, size) {
  const e = Buffer.alloc(32, 0);
  e.write(nameBase, 0, 8, 'ascii');
  e.write(nameExt, 8, 3, 'ascii');
  e.writeUInt8(attr, 11);
  e.writeUInt16LE(cluster, 26);
  e.writeUInt32LE(size, 28);
  return e;
}
function dotEntry(name, cluster) {
  const e = Buffer.alloc(32, 0);
  e.write(name, 0, name.length, 'ascii');
  e.writeUInt8(0x10, 11);
  e.writeUInt16LE(cluster, 26);
  return e;
}
function lfnEntries(name) {
  const is83 = name.length <= 12 && /^[A-Z0-9_~1-9.-]+$/.test(name) &&
    (name.indexOf('.') <= 8) && (name.length - name.indexOf('.') - 1 <= 3 || name.indexOf('.') < 0);
  if (is83) return [];
  const chars = Array.from(name.toUpperCase());
  const slots = Math.ceil(chars.length / 13);
  const out = [];
  for (let i = slots; i >= 1; i--) {
    const e = Buffer.alloc(32, 0);
    e.writeUInt8(i === slots ? 0x40 | i : i, 0);
    const start = (i - 1) * 13;
    const chunk = chars.slice(start, start + 13);
    const buf = Buffer.alloc(26, 0xFF);
    for (let j = 0; j < chunk.length; j++) buf.writeUInt16LE(chunk[j].charCodeAt(0), j * 2);
    if (chunk.length < 13) buf.writeUInt16LE(0x0000, chunk.length * 2);
    buf.copy(e, 1);
    e.writeUInt8(0x0F, 11);
    out.push(e);
  }
  return out;
}

// Pass 1: assign one cluster to each subdirectory (root has none)
for (const d of allDirs) d.cluster = allocCluster();

// Pass 2: write files and directory contents
for (const f of allFiles) {
  f.cluster = allocCluster();
  writeChain(f.cluster, f.data);
}

function writeDir(dir, isRoot) {
  const entries = [];
  if (isRoot) {
    // Volume label entry (attribute 0x08, cluster 0)
    const label = dirent('EFI       ', '   ', 0x08, 0, 0);
    entries.push(label);
  }
  if (!isRoot) {
    entries.push(dotEntry('.', dir.cluster));
    entries.push(dotEntry('..', dir.parent ? dir.parent.cluster : 0));
  }
  for (const n of dir.children) {
    if (n.dir) entries.push(...lfnEntries(n.name), dirent(n.short.base, n.short.ext, 0x10, n.cluster, 0));
    else entries.push(...lfnEntries(n.name), dirent(n.short.base, n.short.ext, 0x20, n.cluster, n.data.length));
  }
  const buf = Buffer.concat(entries);
  if (isRoot) {
    buf.copy(img, rootStart * SECTOR, 0, Math.min(buf.length, ROOT_ENTRIES * 32));
  } else {
    writeChain(dir.cluster, buf);
  }
  for (const c of dir.children) if (c.dir) writeDir(c, false);
}
writeDir({ children: tree, cluster: 0 }, true);

// Write both FAT copies
fat.copy(img, RESERVED * SECTOR);
fat.copy(img, (RESERVED + fatSectors) * SECTOR);
fs.writeFileSync(outPath, img);
console.log(`wrote ${outPath}: ${img.length} bytes, ${clusterCount} clusters, used ${nextCluster - 2}, files=${allFiles.length}, dirs=${allDirs.length}`);
