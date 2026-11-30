// Encoded-sequence files as the desktop reads them.
//
// Three layouts are accepted everywhere: FASTA, FASTQ and tab-delimited
// "Head-Index<TAB>DNA" tables, each optionally gzip-compressed. The C tools read
// FASTA/FASTQ (plain or gzip) themselves; tables are converted to a temporary
// FASTA first. Compression is recognised by its magic bytes, not the file name,
// and the layout by the first non-empty line.
//
// Parsed records are cached per file (path, size and modification time), so
// opening one strand's profile in Batch QC no longer re-reads and re-parses a
// library of hundreds of thousands of strands on every click.
import { closeSync, openSync, readFileSync, readSync, statSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";
import { constants as zlibConstants, gunzipSync } from "node:zlib";

export type SeqRecord = { name: string; seq: string };
export type SequenceFormat = "fasta" | "fastq" | "table";
export type NormalizedInput = { path: string; cleanup: () => void; converted: boolean };

const DNA_LINE_RE = /^[ACGTNacgtn]+$/;
const SNIFF_BYTES = 64 * 1024;
const CACHE_ENTRIES = 2;

function isGzip(head: Uint8Array) {
  return head.length >= 2 && head[0] === 0x1f && head[1] === 0x8b;
}

export function readSequenceText(file: string): string {
  const raw = readFileSync(file);
  return (isGzip(raw) ? gunzipSync(raw) : raw).toString("latin1");
}

// The layout is decided by the first non-empty line. An empty file counts as
// FASTA, which every reader then reports as holding no sequences.
export function formatOfText(text: string): SequenceFormat {
  let start = 0;
  while (start < text.length) {
    let end = text.indexOf("\n", start);
    if (end < 0) end = text.length;
    const line = text.slice(start, end).trim();
    if (line) return line.startsWith(">") ? "fasta" : line.startsWith("@") ? "fastq" : "table";
    start = end + 1;
  }
  return "fasta";
}

// Reads only the head of the file (decompressing what it can of a gzip head).
// An unreadable head is left to the C tools, which name the problem precisely.
export function sniffSequenceFormat(file: string): SequenceFormat {
  const fd = openSync(file, "r");
  let head: Buffer;
  try {
    const buffer = Buffer.alloc(SNIFF_BYTES);
    head = buffer.subarray(0, readSync(fd, buffer, 0, SNIFF_BYTES, 0));
  } finally {
    closeSync(fd);
  }
  if (isGzip(head)) {
    try {
      head = gunzipSync(head, { finishFlush: zlibConstants.Z_SYNC_FLUSH });
    } catch {
      return "fasta";
    }
  }
  return formatOfText(head.toString("latin1"));
}

function headerName(line: string, fallbackIndex: number) {
  return line.slice(1).trim().split(/\s+/)[0] || `seq${fallbackIndex}`;
}

export function parseFastaText(text: string): SeqRecord[] {
  const records: SeqRecord[] = [];
  let name = "";
  let seq: string[] = [];
  const flush = () => {
    if (name) records.push({ name, seq: seq.join("") });
    seq = [];
  };
  for (const rawLine of text.split("\n")) {
    const line = rawLine.replace(/\r$/, "");
    if (line.startsWith(">")) {
      flush();
      name = headerName(line, records.length + 1);
    } else if (name) {
      seq.push(line.trim());
    }
  }
  flush();
  return records;
}

// Multi-line records are allowed; the quality string is consumed by length, so a
// quality line that starts with "@" is not mistaken for the next header.
export function parseFastqText(text: string): SeqRecord[] {
  const records: SeqRecord[] = [];
  const lines = text.split("\n");
  let i = 0;
  while (i < lines.length) {
    const header = lines[i].replace(/\r$/, "");
    i++;
    if (!header.startsWith("@")) continue;
    const name = headerName(header, records.length + 1);
    const parts: string[] = [];
    while (i < lines.length && !lines[i].startsWith("+")) parts.push(lines[i++].replace(/\r$/, "").trim());
    const seq = parts.join("");
    i++;
    let quality = 0;
    while (i < lines.length && quality < seq.length) quality += lines[i++].replace(/\r$/, "").trim().length;
    records.push({ name, seq });
  }
  return records;
}

export function parseTabDelimitedText(text: string): SeqRecord[] {
  const records: SeqRecord[] = [];
  for (const rawLine of text.split("\n")) {
    const line = rawLine.replace(/\r$/, "").trim();
    if (!line) continue;
    const cols = line.split("\t").map((c) => c.trim());
    // The DNA column is the last column that looks like a DNA string; the first
    // column is the record name. Header rows have no DNA column and are skipped.
    let dnaIdx = -1;
    for (let i = cols.length - 1; i >= 0; i--) {
      if (cols[i] && DNA_LINE_RE.test(cols[i])) { dnaIdx = i; break; }
    }
    if (dnaIdx < 0) continue;
    const rawName = cols[0] && dnaIdx !== 0 ? cols[0] : `seq${records.length + 1}`;
    records.push({ name: rawName.replace(/\s+/g, "_"), seq: cols[dnaIdx].toUpperCase() });
  }
  return records;
}

export function parseSequenceText(text: string): SeqRecord[] {
  const format = formatOfText(text);
  if (format === "fastq") return parseFastqText(text);
  return format === "fasta" ? parseFastaText(text) : parseTabDelimitedText(text);
}

type CacheEntry = { key: string; records: SeqRecord[] };
const cache: CacheEntry[] = [];

function cacheKey(file: string) {
  const stat = statSync(file);
  return `${path.resolve(file)}\0${stat.size}\0${stat.mtimeMs}`;
}

// Callers share the cached array and must not modify it.
export function loadSequenceRecords(file: string): SeqRecord[] {
  const key = cacheKey(file);
  const hit = cache.findIndex((entry) => entry.key === key);
  if (hit >= 0) {
    const [entry] = cache.splice(hit, 1);
    cache.unshift(entry);
    return entry.records;
  }
  const records = parseSequenceText(readSequenceText(file));
  cache.unshift({ key, records });
  cache.length = Math.min(cache.length, CACHE_ENTRIES);
  return records;
}

export function clearSequenceCache() {
  cache.length = 0;
}

// A path the C tools can read: FASTA/FASTQ pass through unchanged, tables (or a
// requested primer trim) become a temporary FASTA that cleanup() removes.
export function normalizeToFasta(file: string, primerFront = 0, primerBack = 0): NormalizedInput {
  const needsTrim = primerFront > 0 || primerBack > 0;
  const unchanged = { path: file, cleanup: () => {}, converted: false };
  let format: SequenceFormat;
  try {
    format = sniffSequenceFormat(file);
  } catch (error) {
    if (needsTrim) throw error;
    return unchanged; // a missing or unreadable file: the C tool reports it by name
  }
  if (!needsTrim && format !== "table") return unchanged;
  const records = loadSequenceRecords(file);
  if (records.length === 0) throw new Error(`No sequences found in ${path.basename(file)}.`);
  const fasta = records.map((r) => {
    const seq = needsTrim ? r.seq.slice(primerFront, primerBack > 0 ? r.seq.length - primerBack : undefined) : r.seq;
    return `>${r.name}\n${seq}`;
  }).join("\n") + "\n";
  const stamp = `${Date.now()}-${Math.floor(Math.random() * 1e6)}`;
  const safeBase = path.basename(file).replace(/[^\w.-]/g, "_");
  const out = path.join(tmpdir(), `dstoreqc-${safeBase}-${stamp}.fa`);
  writeFileSync(out, fasta, "utf8");
  return { path: out, cleanup: () => { try { unlinkSync(out); } catch { /* best effort */ } }, converted: true };
}
