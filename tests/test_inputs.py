#!/usr/bin/env python3
"""End-to-end tests for damaged sequence inputs.

A truncated gzip, a corrupt gzip member or a malformed FASTQ record used to end
k-mer counting early with exit status 0, so coverage, Sm, Kn and decoder
predictions were computed from part of a file as if it were all of it. Every
command must now stop with an error that names the file and the reason, and the
kernel must say so in JSON instead of serving the partial index.
"""
import gzip
import json
from pathlib import Path
import random
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
CLI = ROOT / "dstoreqc"
K = 15
READS = 400


def run(*args, stdin=None):
    return subprocess.run([str(CLI), *map(str, args)], input=stdin, capture_output=True,
                          text=True, cwd=ROOT, timeout=120)


def kernel_lines(stdout):
    return [json.loads(line) for line in stdout.splitlines() if line.strip()]


class DamagedInputs(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        rng = random.Random(7)
        self.seqs = ["".join(rng.choice("ACGT") for _ in range(100)) for _ in range(READS)]
        records = "".join(f"@r{i}\n{s}\n+\n{'I' * len(s)}\n" for i, s in enumerate(self.seqs))
        packed = gzip.compress(records.encode())
        self.ok = self.write("ok.fq.gz", packed)
        self.truncated = self.write("truncated.fq.gz", packed[: len(packed) // 2])
        corrupt = bytearray(packed)
        corrupt[len(corrupt) // 2] ^= 0xFF
        self.corrupt = self.write("corrupt.fq.gz", bytes(corrupt))
        lines = records.splitlines(keepends=True)
        bad = lines[:40] + ["@bad\n", "ACGTACGTACGTACGT\n", "+\n", "III\n"] + lines[40:80]
        self.malformed = self.write("malformed.fq", "".join(bad).encode())
        reference = "".join(f">s{i}\n{s}\n" for i, s in enumerate(self.seqs[:20]))
        self.reference = self.write("ref.fa", reference.encode())
        self.reference_truncated = self.write("ref_truncated.fa.gz", gzip.compress(reference.encode())[:300])

    def write(self, name, data):
        path = self.dir / name
        path.write_bytes(data)
        return path

    def assert_rejected(self, result, path, reason):
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn(f"could not read", result.stderr)
        self.assertIn(str(path), result.stderr)
        self.assertIn(reason, result.stderr)

    def test_complete_file_reports_what_was_counted(self):
        result = run("analyze", "-k", K, self.reference, self.ok)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"Counted NGS file 1: {READS} reads, {READS * 100} bases", result.stderr)
        sm = float(result.stdout.strip().splitlines()[-1].split("\t")[7])
        self.assertEqual(sm, 1.0)

    def test_analyze_rejects_damaged_reads(self):
        # zlib words a corrupt member differently across versions, so only the
        # truncated and malformed cases pin the reason.
        cases = ((self.truncated, "unexpected end of file"), (self.corrupt, ""),
                 (self.malformed, "malformed FASTQ record"))
        for path, reason in cases:
            with self.subTest(path=path.name):
                result = run("analyze", "-k", K, self.reference, path)
                self.assert_rejected(result, path, reason)
                # zlib's own "<path>: " prefix is not repeated after ours.
                self.assertEqual(result.stderr.count(str(path)), 1, result.stderr)

    def test_malformed_record_reports_reads_before_it(self):
        result = run("analyze", "-k", K, self.reference, self.malformed)
        self.assertIn("after 10 reads", result.stderr)

    def test_later_damaged_file_fails_the_whole_count(self):
        result = run("analyze", "-k", K, self.reference, self.ok, self.truncated)
        self.assert_rejected(result, self.truncated, "unexpected end of file")
        self.assertIn(f"Counted NGS file 1: {READS} reads", result.stderr)

    def test_damaged_strand_file(self):
        result = run("analyze", "-k", K, self.reference_truncated, self.ok)
        self.assertEqual(result.returncode, 1)
        self.assertIn("could not read strand file", result.stderr)
        result = run("decodability", "-k", K, "--primer", 0, "--index-length", K, "--path-length", 60,
                     self.reference_truncated, self.ok)
        self.assertEqual(result.returncode, 1)
        self.assertIn("could not read strand file", result.stderr)

    def test_decodability_and_report_reject_damaged_reads(self):
        result = run("decodability", "-k", K, "--primer", 0, "--index-length", K, "--path-length", 60,
                     self.reference, self.truncated)
        self.assert_rejected(result, self.truncated, "unexpected end of file")
        output = self.dir / "report.json"
        result = run("report", "-k", K, "-p", 0, "-o", output, self.reference, self.truncated)
        self.assert_rejected(result, self.truncated, "unexpected end of file")
        self.assertFalse(output.exists(), "a failed report must not create its output file")

    def test_kernel_start_reports_the_reason_as_json(self):
        result = run("kernel", "-k", K, self.truncated, stdin="summary\nexit\n")
        self.assertEqual(result.returncode, 1)
        lines = kernel_lines(result.stdout)
        self.assertEqual(len(lines), 1)
        self.assertEqual(lines[0]["type"], "error")
        self.assertIn("unexpected end of file", lines[0]["message"])

    def test_kernel_add_file_keeps_serving_and_says_counts_are_partial(self):
        commands = f"addFile {self.truncated}\nsummary\naddFile {self.ok}\nexit\n"
        result = run("kernel", "-k", K, self.ok, stdin=commands)
        self.assertEqual(result.returncode, 0, result.stderr)
        ready, failed, summary, added, bye = kernel_lines(result.stdout)
        self.assertEqual(failed["type"], "error")
        self.assertIn("unexpected end of file", failed["message"])
        self.assertIn("restart the kernel without this file", failed["message"])
        self.assertEqual(summary["files"], [str(self.ok)])
        self.assertGreater(summary["totalKmerCoverage"], ready["totalKmerCoverage"],
                           "the reads before the error are in the index, as the message says")
        self.assertEqual(added["type"], "summary")
        self.assertEqual(bye["type"], "bye")

    def test_kernel_queries_on_damaged_strand_files(self):
        commands = (f"decodability 0 {K} 60 1:2.55 {self.reference_truncated}\n"
                    f"batch 0 0 {self.reference_truncated}\nexit\n")
        result = run("kernel", "-k", K, self.ok, stdin=commands)
        _, decoder, batch, _ = kernel_lines(result.stdout)
        self.assertEqual(decoder["type"], "error")
        self.assertIn("could not read strand file", decoder["message"])
        self.assertEqual(batch["type"], "batch")
        self.assertIn("unexpected end of file", batch["inputError"])
        self.assertNotIn("inputError", kernel_lines(run("kernel", "-k", K, self.ok,
                         stdin=f"batch 0 0 {self.reference}\nexit\n").stdout)[1])


if __name__ == "__main__":
    unittest.main(verbosity=2)
