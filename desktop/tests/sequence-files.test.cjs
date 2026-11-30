const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const { gzipSync } = require("node:zlib");
const files = require("../dist/sequence-files.js");
const { AgentEvidenceStore, readReferenceSequences } = require("../dist/agent-evidence.js");

function scratch() {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), "dstoreqc-seq-"));
  return { dir, write: (name, data) => { const file = path.join(dir, name); fs.writeFileSync(file, data); return file; } };
}

const FASTA = ">s1 first\nACGT\nACGT\n>s2\nGGGGCCCC\n";
const FASTQ = "@r1 desc\nACGTACGT\n+\n@III+III\n@r2\nTTTT\nGG\n+r2\nIIII\nII\n";
const TABLE = "Head-Index\tDNA\n101010102\tacgtacgt\n101 010 104\tGGGGCCCC\n";

test("each layout parses to the names and sequences the C tools would see", () => {
  assert.deepEqual(files.parseSequenceText(FASTA), [{ name: "s1", seq: "ACGTACGT" }, { name: "s2", seq: "GGGGCCCC" }]);
  // A quality line that starts with "@" or "+" is not a header, and records may span lines.
  assert.deepEqual(files.parseSequenceText(FASTQ), [{ name: "r1", seq: "ACGTACGT" }, { name: "r2", seq: "TTTTGG" }]);
  assert.deepEqual(files.parseSequenceText(TABLE), [{ name: "101010102", seq: "ACGTACGT" }, { name: "101_010_104", seq: "GGGGCCCC" }]);
  assert.deepEqual(files.parseSequenceText(""), []);
  assert.equal(files.formatOfText("\n\n  >x"), "fasta");
  assert.equal(files.formatOfText("@x"), "fastq");
  assert.equal(files.formatOfText("name\tACGT"), "table");
});

test("gzip is recognised by its magic bytes, whatever the file is called", () => {
  const { write } = scratch();
  const fasta = write("library.fa", gzipSync(FASTA));
  const table = write("library.txt", gzipSync(TABLE));
  assert.equal(files.sniffSequenceFormat(fasta), "fasta");
  assert.equal(files.sniffSequenceFormat(table), "table");
  assert.deepEqual(files.loadSequenceRecords(table).map((r) => r.name), ["101010102", "101_010_104"]);
});

test("format sniffing reads only the head of a large gzip file", () => {
  const { write } = scratch();
  let state = 7;
  const base = () => "ACGT"[((state = (state * 1103515245 + 12345) & 0x7fffffff) >>> 16) % 4];
  const body = Array.from({ length: 20000 }, (_, i) => `seq${i}\t${Array.from({ length: 200 }, base).join("")}`).join("\n");
  const file = write("big.tsv.gz", gzipSync(body));
  assert.ok(fs.statSync(file).size > 64 * 1024, "the fixture is larger than the sniffed head");
  assert.equal(files.sniffSequenceFormat(file), "table");
});

test("records are cached until the file changes", () => {
  const { write } = scratch();
  files.clearSequenceCache();
  const file = write("lib.fa", FASTA);
  const first = files.loadSequenceRecords(file);
  assert.equal(files.loadSequenceRecords(file), first, "an unchanged file is not parsed again");
  fs.writeFileSync(file, ">only\nAAAA\n");
  const future = new Date(Date.now() + 5000);
  fs.utimesSync(file, future, future);
  assert.deepEqual(files.loadSequenceRecords(file), [{ name: "only", seq: "AAAA" }]);
});

test("normalizeToFasta passes FASTA/FASTQ through and converts tables to a temporary FASTA", () => {
  const { write } = scratch();
  for (const [name, data] of [["a.fa", FASTA], ["a.fq", FASTQ], ["a.fa.gz", gzipSync(FASTA)]]) {
    const file = write(name, data);
    const norm = files.normalizeToFasta(file);
    assert.equal(norm.path, file);
    assert.equal(norm.converted, false);
  }
  const table = write("lib.tsv", TABLE);
  const norm = files.normalizeToFasta(table);
  assert.equal(norm.converted, true);
  assert.equal(fs.readFileSync(norm.path, "utf8"), ">101010102\nACGTACGT\n>101_010_104\nGGGGCCCC\n");
  norm.cleanup();
  assert.equal(fs.existsSync(norm.path), false);
  assert.throws(() => files.normalizeToFasta(write("empty.tsv", "Head\tDNA\n")), /No sequences found/);
  // A missing file is left to the C tool, which names it in its error.
  assert.equal(files.normalizeToFasta("/no/such/library.fa").path, "/no/such/library.fa");
  const trimmed = files.normalizeToFasta(write("t.fa", FASTA), 2, 2);
  assert.equal(fs.readFileSync(trimmed.path, "utf8"), ">s1\nGTAC\n>s2\nGGCC\n");
  trimmed.cleanup();
});

test("strand lookups for the agent read tables and gzip like Batch QC", async () => {
  const { write } = scratch();
  const signal = new AbortController().signal;
  const table = write("lib.tsv.gz", gzipSync(TABLE));
  const found = await readReferenceSequences(table, new Set(["101_010_104", "missing"]), signal);
  assert.deepEqual([...found], [["101_010_104", "GGGGCCCC"]]);
});

test("decoder settings sent to the kernel name a FASTA even when the library is a table", async () => {
  const { write } = scratch();
  const table = write("lib.tsv", TABLE);
  const store = new AgentEvidenceStore();
  const version = store.activate({ k: 31, threads: 1, readLength: 200 });
  const result = { type: "decodability", k: 31, primerFront: 18, indexLength: 16, pathLength: 148, seedKmer: 3, pathKmers: 149, total: 2,
    ratioFailures: 0, ratioHotspots: [], configs: [{ cutoff: 1, ratio: 2.55, waive: [], extraStep: true, decodable: 2, failures: {} }],
    rows: [{ name: "101010102", failure: "ok", position: -1 }, { name: "101_010_104", failure: "ok", position: -1 }] };
  store.cacheDecodability(version, result, table);
  let seen = null;
  const kernel = { query: async (command) => {
    const file = command.split(" ").slice(5).join(" ");
    seen = { file, text: fs.readFileSync(file, "utf8") };
    return result;
  } };
  const { backend } = store.open({}, kernel);
  await backend.evaluateDecoderSettings([{ cutoff: 1, ratio: 2.55, waive: [], extraStep: true }], new AbortController().signal);
  assert.notEqual(seen.file, table);
  assert.match(seen.text, /^>101010102\nACGTACGT\n/);
  assert.equal(fs.existsSync(seen.file), false, "the temporary FASTA is removed after the query");
});
