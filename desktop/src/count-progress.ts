// Progress of k-mer counting, read from the C tools' stderr.
//
// dstoreqc writes, for every read file it counts:
//   Counting NGS file 2 ......
//   Counting NGS file 2: 12582912 reads so far     (every few seconds on long files)
//   Counted NGS file 2: 20000000 reads, 3000000000 bases
// The desktop turns these into a status line and uses them as a heartbeat, so a
// large file is not mistaken for a stalled one.

export type CountProgress = { file: number; reads: number; done: boolean; bases?: number };

const STARTED = /^Counting NGS file (\d+) \.+$/;
const RUNNING = /^Counting NGS file (\d+): (\d+) reads so far$/;
const DONE = /^Counted NGS file (\d+): (\d+) reads, (\d+) bases$/;

export function parseCountProgress(line: string): CountProgress | null {
  const text = line.trim();
  let match = DONE.exec(text);
  if (match) return { file: Number(match[1]), reads: Number(match[2]), bases: Number(match[3]), done: true };
  match = RUNNING.exec(text);
  if (match) return { file: Number(match[1]), reads: Number(match[2]), done: false };
  match = STARTED.exec(text);
  if (match) return { file: Number(match[1]), reads: 0, done: false };
  return null;
}

// "so far" lines are a heartbeat; they would only clutter a log.
export function isHeartbeatLine(line: string) {
  return RUNNING.test(line.trim());
}

export function formatReadCount(reads: number) {
  if (!Number.isFinite(reads) || reads < 0) return "0";
  if (reads < 10_000) return String(Math.round(reads));
  if (reads < 1_000_000) return `${(reads / 1_000).toFixed(1)} k`;
  if (reads < 1_000_000_000) return `${(reads / 1_000_000).toFixed(1)} M`;
  return `${(reads / 1_000_000_000).toFixed(2)} G`;
}

export function describeCountProgress(progress: CountProgress, totalFiles?: number) {
  const of = totalFiles && totalFiles >= progress.file ? ` of ${totalFiles}` : "";
  const reads = progress.done ? `${formatReadCount(progress.reads)} reads counted` : progress.reads > 0 ? `${formatReadCount(progress.reads)} reads` : "starting";
  return `file ${progress.file}${of} · ${reads}`;
}

// Splits a byte stream into complete lines; a partial line waits for its end.
export class LineSplitter {
  private rest = "";

  push(chunk: string): string[] {
    const text = this.rest + chunk;
    const lines = text.split("\n");
    this.rest = lines.pop() ?? "";
    return lines.map((line) => line.replace(/\r$/, ""));
  }

  flush(): string[] {
    const rest = this.rest;
    this.rest = "";
    return rest ? [rest.replace(/\r$/, "")] : [];
  }
}
