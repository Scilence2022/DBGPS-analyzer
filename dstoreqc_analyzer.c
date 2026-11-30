#include <stdio.h>
#include <stdint.h>
#include <zlib.h>
#include <stdlib.h>
#include <inttypes.h>
#include <time.h>
#include <string.h>
#include <ctype.h>
#include <sys/types.h>
#include <limits.h>
#include <errno.h>

#include "dstoreqc_cli.h"
#include "ketopt.h" // command-line argument parser
#include "kthread.h" // multi-threading models: pipeline and multi-threaded for loop


#include "kseq.h" // FASTA/Q parser
KSEQ_INIT(gzFile, gzread)

#define DSTOREQC_KC_BITS 14
#include "dstoreqc_core.h" // shared k-mer / hash-table core
#include "dstoreqc_decodability.h" // decoder acceptance rule over path coverage
#include "vendor/bfc/bbf.h"

#define Max_Path_Num 10000
#define Max_Path_Len 300
#define Max_Kmer_Tree_Depth 6
#define Max_Index_Start_Kmers 32
#define Max_Index_Enumerate_Bases 10
// Removed Max_Cov_Ratio define, now using a variable instead



typedef struct {
    char base;
    char *kmer;
    int coverage;
} kmer_branch_t;

typedef struct {
    char *kmer;
    int coverage;
} start_kmer_t;

typedef struct {
    start_kmer_t items[Max_Index_Start_Kmers];
    int count;
    int max_coverage;
    int limited;
} start_kmer_list_t;

static int clamp_tree_depth(int depth);

typedef struct {
    const char *file;
    bfc_bf_t *bloom;
    uint64_t target_keys;
    int bits_per_key;
} reference_index_t;

/* Preload every reference key with count zero. The table's structure stays
 * immutable during read counting; each shard has just one counter writer. */
static kc_c4x_t *load_reference_index(const char *file, int k, int p,
                                     int bits_per_key, reference_index_t *ref)
{
    gzFile fp = gzopen(file, "r");
    if (fp == NULL) {
        fprintf(stderr, "Error: could not open Bloom reference file %s\n", file);
        return NULL;
    }
    kc_c4x_t *h = calloc(1, sizeof(*h));
    if (h == NULL) { gzclose(fp); return NULL; }
    h->p = p;
    h->h = calloc((size_t)1 << p, sizeof(*h->h));
    if (h->h == NULL) { free(h); gzclose(fp); return NULL; }
    for (int j = 0; j < 1 << p; ++j) {
        h->h[j] = kc_c4_init();
        if (h->h[j] == NULL) {
            fprintf(stderr, "Error: allocating Bloom reference index\n");
            c4x_destroy(h);
            gzclose(fp);
            return NULL;
        }
    }
    kseq_t *ks = kseq_init(fp);
    uint64_t mask = (1ULL << (k * 2)) - 1;
    uint64_t shift = (k - 1) * 2;
    int ret, failed = 0;
    while ((ret = kseq_read(ks)) >= 0) {
        uint64_t x[2] = {0, 0};
        int l = 0;
        for (size_t i = 0; i < ks->seq.l; ++i) {
            int c = seq_nt4_table[(uint8_t)ks->seq.s[i]];
            if (c >= 4) { l = 0; x[0] = x[1] = 0; continue; }
            x[0] = (x[0] << 2 | c) & mask;
            x[1] = x[1] >> 2 | (uint64_t)(3 - c) << shift;
            if (l < k) ++l;
            if (l < k) continue;
            uint64_t key = hash64(x[0] < x[1] ? x[0] : x[1], mask);
            int absent;
            kc_c4_put(h->h[key & ((1 << p) - 1)], key >> p << KC_BITS, &absent);
            if (absent < 0) { failed = 1; break; }
            if (absent) ++ref->target_keys;
        }
        if (failed) break;
    }
    int zerr = Z_OK;
    gzerror(fp, &zerr);
    kseq_destroy(ks);
    gzclose(fp);
    if (failed || ret < -1 || (zerr != Z_OK && zerr != Z_STREAM_END) || ref->target_keys == 0) {
        fprintf(stderr, "Error: Bloom reference is empty, malformed, unreadable, or could not be indexed: %s\n", file);
        c4x_destroy(h);
        return NULL;
    }
    if (ref->target_keys > (1ULL << 55) / (unsigned)bits_per_key) {
        fprintf(stderr, "Error: Bloom reference filter is too large\n");
        c4x_destroy(h);
        return NULL;
    }
    uint64_t bits = ref->target_keys * (unsigned)bits_per_key;
    int n_shift = BFC_BLK_SHIFT;
    while ((1ULL << n_shift) < bits) ++n_shift;
    ref->bloom = bfc_bf_init(n_shift, 6);
    if (ref->bloom == NULL) {
        fprintf(stderr, "Error: could not allocate Bloom filter\n");
        c4x_destroy(h);
        return NULL;
    }
    ref->file = file;
    ref->bits_per_key = bits_per_key;
    for (int j = 0; j < 1 << p; ++j) {
        kc_c4_t *g = h->h[j];
        for (khint_t i = 0; i < kh_end(g); ++i) {
            if (!kh_exist(g, i)) continue;
            uint64_t hash = ((kh_key(g, i) >> KC_BITS) << p) | (uint64_t)j;
            bfc_bf_insert(ref->bloom, kmer_mix(hash));
        }
    }
    fprintf(stderr, "Bloom reference mode: %" PRIu64 " target keys, %" PRIu64 " filter bytes; global Noise/Kn and graph queries unavailable\n",
            ref->target_keys, (uint64_t)1 << (n_shift - 3));
    return h;
}

static int reference_contains_sequence(kc_c4x_t *h, int k, const char *seq, int len)
{
    uint64_t mask = (1ULL << (k * 2)) - 1;
    for (int i = 0; i <= len - k; ++i) {
        uint64_t key = actgkmer_hashkey((unsigned char *)seq + i, (unsigned char)k);
        uint64_t hash = hash64(key, mask);
        kc_c4_t *g = h->h[hash & ((1 << h->p) - 1)];
        if (kc_c4_get(g, hash >> h->p << KC_BITS) == kh_end(g)) return 0;
    }
    return 1;
}

typedef struct {
    int n, m;
    uint64_t *a;
} buf_c4_t;


static inline void c4x_insert_buf(buf_c4_t *buf, int p, uint64_t y) // insert a k-mer $y to a linear buffer
{
    int pre = y & ((1<<p) - 1);
    buf_c4_t *b = &buf[pre];
    if (b->n == b->m) {
        b->m = b->m < 8? 8 : b->m + (b->m>>1);
        REALLOC(b->a, b->m);
    }
    b->a[b->n++] = y;
}

static void count_seq_buf(buf_c4_t *buf, int k, int p, int len, const char *seq)
{
    int i, l;
    uint64_t x[2], mask = (1ULL<<k*2) - 1, shift = (k - 1) * 2;
    for (i = l = 0, x[0] = x[1] = 0; i < len; ++i) {
        int c = seq_nt4_table[(uint8_t)seq[i]];
        if (c < 4) { // not an "N" base
            x[0] = (x[0] << 2 | c) & mask;                  // forward strand
            x[1] = x[1] >> 2 | (uint64_t)(3 - c) << shift;  // reverse strand
            if (++l >= k) { // we find a k-mer
                uint64_t y = x[0] < x[1]? x[0] : x[1];
                c4x_insert_buf(buf, p, hash64(y, mask));
            }
        } else l = 0, x[0] = x[1] = 0; // if there is an "N", restart
    }
}

typedef struct { // global data structure for kt_pipeline()
    int k, block_len, n_thread, read_len;
    kseq_t *ks;
    kc_c4x_t *h;
    const reference_index_t *reference;
    int status;              // last kseq_read() result; < -1 stops the pipeline
    int file_number;         // 1-based, for progress lines
    uint64_t reads, bases;   // every record read, including ones shorter than k
    time_t last_report;
} pldat_t;

/* Seconds between "so far" progress lines while one file is being counted. */
#ifndef COUNT_PROGRESS_SECONDS
#define COUNT_PROGRESS_SECONDS 5
#endif

typedef struct { // data structure for each step in kt_pipeline()
    pldat_t *p;
    int n, m, sum_len, nk;
    int *len;
    char **seq;
    buf_c4_t *buf;
} stepdat_t;

static void worker_for(void *data, long i, int tid) // callback for kt_for()
{
    (void)tid;
    stepdat_t *s = (stepdat_t*)data;
    buf_c4_t *b = &s->buf[i];
    kc_c4_t *h = s->p->h->h[i];

    int j, p = s->p->h->p;
    for (j = 0; j < b->n; ++j) {
        khint_t k;
        int absent;
        if (s->p->reference) {
            const bfc_bf_t *bloom = s->p->reference->bloom;
            if (bfc_bf_get(bloom, kmer_mix(b->a[j])) != bloom->n_hashes) continue;
            k = kc_c4_get(h, b->a[j] >> p << KC_BITS);
            if (k == kh_end(h)) continue; /* Bloom false positive, not a target */
        } else {
            k = kc_c4_put(h, b->a[j] >> p << KC_BITS, &absent);
        }
        if ((kh_key(h, k)&KC_MAX) < KC_MAX) ++kh_key(h, k);
    }
}

static void *worker_pipeline(void *data, int step, void *in) // callback for kt_pipeline()
{
    pldat_t *p = (pldat_t*)data;
    if (step == 0) { // step 1: read a block of sequences
        int ret;
        stepdat_t *s;
        if (p->status < -1) return 0; // a malformed record ends the file
        CALLOC(s, 1);
        s->p = p;
        while ((ret = kseq_read(p->ks)) >= 0) {
            int l = p->ks->seq.l;
            ++p->reads;
            p->bases += (uint64_t)l;
            if ((p->reads & 0xFFFF) == 0) {
                time_t now = time(NULL);
                if (now - p->last_report >= COUNT_PROGRESS_SECONDS) {
                    fprintf(stderr, "Counting NGS file %d: %" PRIu64 " reads so far\n", p->file_number, p->reads);
                    p->last_report = now;
                }
            }
            if (l < p->k) continue;
            if (s->n == s->m) {
                s->m = s->m < 16? 16 : s->m + (s->n>>1);
                REALLOC(s->len, s->m);
                REALLOC(s->seq, s->m);
            }
            MALLOC(s->seq[s->n], l);
            memcpy(s->seq[s->n], p->ks->seq.s, l);
            s->len[s->n++] = l;
            s->sum_len += l;
            s->nk += l - p->k + 1;
            if (s->sum_len >= p->block_len)
                break;
        }
        if (ret < 0) p->status = ret;
        if (s->sum_len == 0) free(s);
        else return s;
    } else if (step == 1) { // step 2: extract k-mers
        stepdat_t *s = (stepdat_t*)in;
        int i, n = 1<<p->h->p, m;
        CALLOC(s->buf, n);
        m = (int)(s->nk * 1.2 / n) + 1;
        for (i = 0; i < n; ++i) {
            s->buf[i].m = m;
            MALLOC(s->buf[i].a, m);
        }
        for (i = 0; i < s->n; ++i) {
            //read_len
            if(p->read_len > 0 && p->read_len < s->len[i]){
                count_seq_buf(s->buf, p->k, p->h->p, p->read_len, s->seq[i]);
            }else{
                count_seq_buf(s->buf, p->k, p->h->p, s->len[i], s->seq[i]);
            }
            free(s->seq[i]);
        }
        free(s->seq); free(s->len);
        return s;
    } else if (step == 2) { // step 3: insert k-mers to hash table
        stepdat_t *s = (stepdat_t*)in;
        int i, n = 1<<p->h->p;
        kt_for(p->n_thread, worker_for, s, n);
        for (i = 0; i < n; ++i) free(s->buf[i].a);
        free(s->buf); free(s);
    }
    return 0;
}



/* Why a FASTA/FASTQ stream stopped early, or NULL when it reached a clean end.
 * kseq reports a malformed FASTQ record as -2; zlib reports a truncated gzip
 * member as Z_BUF_ERROR and corrupt data as Z_DATA_ERROR. Either way the records
 * after that point were never read, so every count derived from them is short. */
static const char *sequence_input_error(gzFile fp, int status, const char *path)
{
    int zerr = Z_OK;
    const char *message = gzerror(fp, &zerr);
    if (zerr == Z_BUF_ERROR) return "unexpected end of file (truncated gzip?)";
    if (zerr != Z_OK && zerr != Z_STREAM_END) {
        /* zlib prefixes its message with "<path>: "; the caller names the file. */
        size_t n = strlen(path);
        if (message && strncmp(message, path, n) == 0 && strncmp(message + n, ": ", 2) == 0) message += n + 2;
        return message && *message ? message : "decompression error";
    }
    if (status == -2) return "malformed FASTQ record (quality and sequence lengths differ)";
    if (status < -2) return "read error";
    return NULL;
}

typedef enum { COUNT_OK = 0, COUNT_OPEN_FAILED, COUNT_READ_FAILED } count_status_t;

/* Room for a long path, the reason and the kernel's restart advice. */
#define COUNT_ERROR_SIZE 4608

/* Count the k-mers of NGS file $fn into a sharded saturating-count hash set.
 * When *$h is NULL a fresh table with 1<<p shards is allocated (the first file);
 * otherwise the existing table is extended in place (incremental counting of
 * additional files). $file_number labels the progress lines on stderr.
 *
 * COUNT_READ_FAILED means the file was truncated or malformed: *$h then holds
 * the counts of every record before the error and must not be reported as if
 * the file had been read. $err receives a message naming the file. */
static count_status_t count_file_into(const char *fn, kc_c4x_t **h, int k, int p,
                                      int block_size, int n_thread, int read_len, const reference_index_t *reference,
                                      int file_number, char *err, size_t err_size)
{
    pldat_t pl;
    gzFile fp;
    fprintf(stderr, "Counting NGS file %d ......\n", file_number);
    if ((fp = gzopen(fn, "r")) == 0) {
        snprintf(err, err_size, "could not open NGS file %s", fn);
        return COUNT_OPEN_FAILED;
    }
    memset(&pl, 0, sizeof(pl));
    pl.ks = kseq_init(fp);
    pl.k = k;
    pl.read_len = read_len > k ? read_len : k;
    pl.n_thread = n_thread;
    pl.h = *h ? *h : c4x_init(p);
    pl.reference = reference;
    pl.block_len = block_size;
    pl.file_number = file_number;
    pl.last_report = time(NULL);
    kt_pipeline(3, worker_pipeline, &pl, 3);
    *h = pl.h;
    /* gzerror()'s message belongs to the stream, so format it before gzclose(). */
    const char *problem = sequence_input_error(fp, pl.status, fn);
    if (problem) snprintf(err, err_size, "could not read NGS file %s: %s after %" PRIu64 " reads", fn, problem, pl.reads);
    kseq_destroy(pl.ks);
    gzclose(fp);
    if (problem) return COUNT_READ_FAILED;
    fprintf(stderr, "Counted NGS file %d: %" PRIu64 " reads, %" PRIu64 " bases\n", file_number, pl.reads, pl.bases);
    return COUNT_OK;
}

/* Count every NGS file in order, stopping at the first one that cannot be read. */
static count_status_t count_files_into(char **files, int file_count, kc_c4x_t **h, int k, int p, int block_size,
                                       int n_thread, int read_len, const reference_index_t *reference,
                                       char *err, size_t err_size)
{
    for (int i = 0; i < file_count; ++i) {
        count_status_t status = count_file_into(files[i], h, k, p, block_size, n_thread, read_len, reference,
                                                i + 1, err, err_size);
        if (status != COUNT_OK) return status;
    }
    return COUNT_OK;
}

// Add a structure to store ratio range information
typedef struct {
    int max_positions;    // Maximum number of positions tracked
    int positions;        // Current number of positions tracked
    double *min_ratios;   // Array of minimum ratios for each position
    double *max_ratios;   // Array of maximum ratios for each position
    int initialized;      // Flag to indicate if min/max values are initialized
} ratio_range_t;

// Function to initialize ratio range data structure
ratio_range_t* init_ratio_range() {
    ratio_range_t *range;
    CALLOC(range, 1);
    range->max_positions = 1000; // Start with space for 1000 positions
    range->positions = 0;
    MALLOC(range->min_ratios, range->max_positions);
    MALLOC(range->max_ratios, range->max_positions);
    range->initialized = 0;
    return range;
}

// Function to update ratio range with a new set of ratios
void update_ratio_range(ratio_range_t *range, double *ratios, int count) {
    if (count <= 0) return;
    
    // Resize arrays if needed
    if (count > range->max_positions) {
        range->max_positions = count * 2; // Double the size
        REALLOC(range->min_ratios, range->max_positions);
        REALLOC(range->max_ratios, range->max_positions);
    }
    
    // Update positions count if this sequence has more positions
    if (count > range->positions) {
        range->positions = count;
    }
    
    // Initialize or update min/max values
    if (!range->initialized) {
        // First sequence, just copy the values
        for (int i = 0; i < count; i++) {
            range->min_ratios[i] = ratios[i];
            range->max_ratios[i] = ratios[i];
        }
        range->initialized = 1;
    } else {
        // Update min/max values
        for (int i = 0; i < count; i++) {
            if (i < range->positions) {
                if (ratios[i] < range->min_ratios[i]) {
                    range->min_ratios[i] = ratios[i];
                }
                if (ratios[i] > range->max_ratios[i]) {
                    range->max_ratios[i] = ratios[i];
                }
            }
        }
    }
}

// Function to write ratio range to file
void write_ratio_range(FILE *fp, ratio_range_t *range) {
    if (!range || !range->initialized) return;
    
    // Write min values
    for (int i = 0; i < range->positions; i++) {
        fprintf(fp, "%.3f ", range->min_ratios[i]);
    }
    fprintf(fp, "\n");
    
    // Write max values
    for (int i = 0; i < range->positions; i++) {
        fprintf(fp, "%.3f ", range->max_ratios[i]);
    }
    fprintf(fp, "\n");
}

// Function to free ratio range data
void free_ratio_range(ratio_range_t *range) {
    if (!range) return;
    free(range->min_ratios);
    free(range->max_ratios);
    free(range);
}

// Per-strand and per-k-mer statistics gathered in a single pass over the strand
// file, so the ratio x coverage grid can be evaluated without re-reading the
// file or re-scanning the sequencing hash for every cell.
typedef struct {
    int strand_num;          // every record (incl. too-short); Sm denominator
    int strand_cap;
    int *min_cov;            // per strand; INT_MIN when the strand has no k-mers
    double *max_ratio;       // per strand maximum adjacent coverage ratio
    long long target_total;  // number of distinct target k-mers
    long long *target_hist;  // [0..KC_MAX]: distinct target k-mers by sequencing coverage
    long long *seq_hist;     // [0..KC_MAX]: sequencing k-mers by coverage
} eval_cache_t;

static void free_eval_cache(eval_cache_t *c) {
    free(c->min_cov);
    free(c->max_ratio);
    free(c->target_hist);
    free(c->seq_hist);
}

// Adjacent-coverage ratio (defined below); forward-declared so build_eval_cache
// can share the one definition instead of re-inlining the four-branch formula.
static double coverage_ratio(int a, int b);

// Build the evaluation cache in one pass: per-strand min coverage and max
// adjacent ratio, the distinct-target-k-mer coverage histogram, the sequencing
// coverage histogram, and (once) the optional cov_details / cov_ratios /
// ratio_range outputs. Returns 0 on success, -1 if $fn cannot be opened, and -2
// with $err set if it is truncated or malformed (the cache is then freed).
static int build_eval_cache(eval_cache_t *cache, const char *fn, int k, kc_c4x_t *h,
                            int skip_ratios, int primer_len, FILE *cov_details_fp, FILE *cov_ratios_fp,
                            ratio_range_t *ratio_range, const reference_index_t *reference,
                            char *err, size_t err_size)
{
    gzFile fp;
    int status;
    if ((fp = gzopen(fn, "r")) == 0) return -1;
    kseq_t *ks = kseq_init(fp);
    uint64_t mask = (1ULL << k * 2) - 1;

    cache->strand_num = 0;
    cache->strand_cap = 0;
    cache->min_cov = NULL;
    cache->max_ratio = NULL;
    cache->target_total = 0;
    CALLOC(cache->target_hist, KC_MAX + 1);
    CALLOC(cache->seq_hist, KC_MAX + 1);

    kc_c4x_t *tracker = reference ? NULL : c4x_init(KC_BITS);
    int *coverages = NULL;
    int coverages_cap = 0;
    kmer_set_t seen = {0}; // reusable per-strand dedup scratch (O(n) vs O(n^2))

    while ((status = kseq_read(ks)) >= 0) {
        int idx = cache->strand_num++;
        if (idx >= cache->strand_cap) {
            cache->strand_cap = cache->strand_cap ? cache->strand_cap * 2 : 256;
            REALLOC(cache->min_cov, cache->strand_cap);
            REALLOC(cache->max_ratio, cache->strand_cap);
        }
        cache->min_cov[idx] = INT_MIN; // never counts as recovered unless set below
        cache->max_ratio[idx] = 0.0;

        int l = trimmed_len_for(ks->seq.l, primer_len);
        if (l < k) continue;

        uint64_t *kms;
        MALLOC(kms, l - k + 1);
        int km_num = seq_kmers_dedup(kms, &seen, k, l, ks->seq.s + primer_len);
        if (km_num == 0) { free(kms); continue; }

        if (km_num > coverages_cap) { coverages_cap = km_num * 2; REALLOC(coverages, coverages_cap); }
        for (int i = 0; i < km_num; i++) coverages[i] = kmer_cov(kms[i], mask, h);

        int min_cov = coverages[0];
        for (int i = 1; i < km_num; i++)
            if (coverages[i] < min_cov) min_cov = coverages[i];

        double max_ratio = 0.0;
        if (km_num >= 2) {
            int ratios_counted = 0;
            for (int i = 1; i < km_num; i++) {
                if (coverages[i - 1] == 0 || coverages[i] == 0) { max_ratio = 0.0; break; }
                double r = (coverages[i - 1] >= coverages[i])
                    ? (double)coverages[i - 1] / coverages[i]
                    : (double)coverages[i] / coverages[i - 1];
                if (++ratios_counted <= skip_ratios) continue;
                if (r > max_ratio) max_ratio = r;
            }
        }
        cache->min_cov[idx] = min_cov;
        cache->max_ratio[idx] = max_ratio;

        if (cov_details_fp != NULL) {
            fprintf(cov_details_fp, "%s\t", ks->name.s);
            for (int i = 0; i < km_num; i++) fprintf(cov_details_fp, "%d ", coverages[i]);
            fprintf(cov_details_fp, "\n");
        }

        if (cov_ratios_fp != NULL && km_num >= 2) {
            fprintf(cov_ratios_fp, "%s\t", ks->name.s);
            double *ratios;
            int ratio_count = km_num - 1;
            MALLOC(ratios, ratio_count);
            for (int i = 0; i < ratio_count; i++) {
                ratios[i] = coverage_ratio(coverages[i], coverages[i + 1]);
                fprintf(cov_ratios_fp, "%.3f ", ratios[i]);
            }
            fprintf(cov_ratios_fp, "\n");
            if (ratio_count > 0 && ratio_range) update_ratio_range(ratio_range, ratios, ratio_count);
            free(ratios);
        }

        for (int j = 0; tracker && j < km_num; j++) {
            if (kc_c4x_mark(kms[j], mask, tracker)) { // new distinct target k-mer
                int c = coverages[j];
                if (c > KC_MAX) c = KC_MAX;
                cache->target_hist[c]++;
                cache->target_total++;
            }
        }
        free(kms);
    }

    free(coverages);
    kmer_set_destroy(&seen);
    c4x_destroy(tracker);
    const char *problem = sequence_input_error(fp, status, fn);
    if (problem) snprintf(err, err_size, "could not read strand file %s: %s after %d records", fn, problem, cache->strand_num);
    kseq_destroy(ks);
    gzclose(fp);
    if (problem) {
        free_eval_cache(cache);
        return -2;
    }

    for (int j = 0; j < 1 << h->p; ++j) { // sequencing-hash coverage histogram
        kc_c4_t *g = h->h[j];
        for (khint_t kk = 0; kk < kh_end(g); ++kk)
            if (kh_exist(g, kk)) {
                int c = kh_key(g, kk) & KC_MAX;
                if (reference) {
                    cache->target_hist[c]++;
                    cache->target_total++;
                } else if (c >= 1) cache->seq_hist[c]++;
            }
    }
    return 0;
}

// suffix[idx] = sum_{c=idx}^{KC_MAX} hist[c]; idx is clamped into [0, KC_MAX+1].
static long long suffix_at(const long long *suffix, long idx) {
    if (idx < 0) idx = 0;
    if (idx > KC_MAX + 1) idx = KC_MAX + 1;
    return suffix[idx];
}

/* Distinct keys across all shards; 64-bit because deep runs exceed INT_MAX. */
static uint64_t kc_c4x_t_size(kc_c4x_t *h, int p){
    uint64_t total_size = 0;
    for (int i = 0; i < 1<<p; ++i) total_size += kh_size(h->h[i]);
    return total_size;
}

static unsigned long long kc_c4x_total_abundance(kc_c4x_t *h)
{
    unsigned long long total = 0;
    if (h == 0) return total;

    for (int j = 0; j < 1<<h->p; ++j) {
        kc_c4_t *g = h->h[j];
        khint_t kk;
        for (kk = 0; kk < kh_end(g); ++kk) {
            if (kh_exist(g, kk)) {
                total += (unsigned long long)(kh_key(g, kk) & KC_MAX);
            }
        }
    }

    return total;
}

static void json_string(FILE *fp, const char *s)
{
    fputc('"', fp);
    for (const unsigned char *p = (const unsigned char*)s; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', fp);
            fputc(*p, fp);
        } else if (*p == '\n') {
            fputs("\\n", fp);
        } else if (*p == '\r') {
            fputs("\\r", fp);
        } else if (*p == '\t') {
            fputs("\\t", fp);
        } else if (*p < 32) {
            fprintf(fp, "\\u%04x", *p);
        } else {
            fputc(*p, fp);
        }
    }
    fputc('"', fp);
}

static void json_string_n(FILE *fp, const char *s, int n)
{
    fputc('"', fp);
    for (int i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == '"' || ch == '\\') {
            fputc('\\', fp);
            fputc(ch, fp);
        } else if (ch == '\n') {
            fputs("\\n", fp);
        } else if (ch == '\r') {
            fputs("\\r", fp);
        } else if (ch == '\t') {
            fputs("\\t", fp);
        } else if (ch < 32) {
            fprintf(fp, "\\u%04x", ch);
        } else {
            fputc(ch, fp);
        }
    }
    fputc('"', fp);
}

static void emit_error_json(const char *message)
{
    fprintf(stdout, "{\"type\":\"error\",\"message\":");
    json_string(stdout, message);
    fprintf(stdout, "}\n");
    fflush(stdout);
}

static char *trim_left(char *s)
{
    while (*s && isspace((unsigned char)*s)) ++s;
    return s;
}

static void trim_right(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
}

static int command_equals(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int parse_nonnegative_int_token(char **arg, int fallback, int *out)
{
    char *s;
    char *end;
    long value;

    if (arg == 0 || *arg == 0 || **arg == '\0') {
        *out = fallback;
        return 1;
    }

    s = trim_left(*arg);
    if (*s == '\0') {
        *arg = s;
        *out = fallback;
        return 1;
    }

    value = strtol(s, &end, 10);
    if (end == s || value < 0) return 0;

    *out = clamp_tree_depth((int)value);
    *arg = trim_left(end);
    return 1;
}

static int parse_positive_int_token(char **arg, int fallback, int *out)
{
    char *s;
    char *end;
    long value;

    if (arg == 0 || *arg == 0 || **arg == '\0') {
        *out = fallback;
        return 1;
    }

    s = trim_left(*arg);
    if (*s == '\0') {
        *arg = s;
        *out = fallback;
        return 1;
    }

    value = strtol(s, &end, 10);
    if (end == s || value < 1 || value > Max_Path_Len) return 0;

    *out = (int)value;
    *arg = trim_left(end);
    return 1;
}

static int parse_unbounded_nonnegative_int_token(char **arg, int fallback, int *out)
{
    char *s;
    char *end;
    long value;

    if (arg == 0 || *arg == 0 || **arg == '\0') {
        *out = fallback;
        return 1;
    }

    s = trim_left(*arg);
    if (*s == '\0') {
        *arg = s;
        *out = fallback;
        return 1;
    }

    value = strtol(s, &end, 10);
    if (end == s || value < 0 || value > INT_MAX) return 0;

    *out = (int)value;
    *arg = trim_left(end);
    return 1;
}

static char *normalize_dna_arg(const char *arg, int *out_len, char *err, size_t err_len)
{
    int n = 0;
    char *seq;

    if (arg == 0) {
        snprintf(err, err_len, "missing DNA sequence argument");
        return 0;
    }

    MALLOC(seq, strlen(arg) + 1);
    for (const unsigned char *p = (const unsigned char*)arg; *p; ++p) {
        if (isspace(*p)) continue;
        unsigned char b = (unsigned char)toupper(*p);
        if (b != 'A' && b != 'C' && b != 'G' && b != 'T') {
            snprintf(err, err_len, "invalid DNA base '%c'; only A/C/G/T are supported", *p);
            free(seq);
            return 0;
        }
        seq[n++] = (char)b;
    }

    if (n == 0) {
        snprintf(err, err_len, "empty DNA sequence argument");
        free(seq);
        return 0;
    }

    seq[n] = '\0';
    *out_len = n;
    return seq;
}

static char *copy_dna_slice(const char *seq, int start, int len)
{
    char *out;
    MALLOC(out, len + 1);
    memcpy(out, seq + start, len);
    out[len] = '\0';
    return out;
}

static void canonical_kmer_string(const char *seq, int k, char *canonical)
{
    uint64_t key = actgkmer_hashkey((unsigned char*)seq, (unsigned char)k);
    uint64_acgt(key, (unsigned char*)canonical, (unsigned char)k);
    canonical[k] = '\0';
}

static int kmer_string_coverage(const char *seq, int k, uint64_t mask, kc_c4x_t *h)
{
    uint64_t key = actgkmer_hashkey((unsigned char*)seq, (unsigned char)k);
    return kmer_cov(key, mask, h);
}

static char *index_token_to_dna(const char *token, int *out_len, char *err, size_t err_len)
{
    int digit_count = 0;
    int start = 0;
    int current_len;
    int rev_len = 0;
    int rev_cap;
    unsigned char *digits;
    char *reversed;
    char *seq;

    if (token == 0 || *token == '\0') {
        snprintf(err, err_len, "missing index argument");
        return 0;
    }

    size_t token_len = strlen(token);
    if (token_len > (size_t)(INT_MAX - 2) / 2) {
        snprintf(err, err_len, "index argument is too long");
        return 0;
    }
    MALLOC(digits, token_len + 1);
    for (const unsigned char *p = (const unsigned char*)token; *p; ++p) {
        if (isspace(*p)) continue;
        if (!isdigit(*p)) {
            snprintf(err, err_len, "invalid decimal index digit '%c'; only 0-9 are supported", *p);
            free(digits);
            return 0;
        }
        digits[digit_count++] = (unsigned char)(*p - '0');
    }

    if (digit_count < 1) {
        snprintf(err, err_len, "empty index argument");
        free(digits);
        return 0;
    }
    /* Decimal-to-base-4 expansion uses fewer than two bases per digit. */
    if (digit_count > (INT_MAX - 2) / 2) {
        snprintf(err, err_len, "index argument is too long");
        free(digits);
        return 0;
    }

    while (start < digit_count && digits[start] == 0) ++start;
    if (start == digit_count) {
        MALLOC(seq, 2);
        seq[0] = (char)nt4_seq_table[0];
        seq[1] = '\0';
        *out_len = 1;
        free(digits);
        return seq;
    }

    current_len = digit_count - start;
    memmove(digits, digits + start, current_len);
    rev_cap = digit_count * 2 + 2;
    MALLOC(reversed, rev_cap);

    while (current_len > 0) {
        int carry = 0;
        int write = 0;
        int seen_nonzero = 0;

        for (int i = 0; i < current_len; ++i) {
            int value = carry * 10 + digits[i];
            int quotient = value / 4;
            carry = value % 4;
            if (quotient > 0 || seen_nonzero) {
                digits[write++] = (unsigned char)quotient;
                seen_nonzero = 1;
            }
        }

        if (rev_len + 1 >= rev_cap) {
            rev_cap *= 2;
            REALLOC(reversed, rev_cap);
        }
        reversed[rev_len++] = (char)nt4_seq_table[carry];
        current_len = write;
    }

    MALLOC(seq, rev_len + 1);
    for (int i = 0; i < rev_len; ++i) {
        seq[i] = reversed[rev_len - 1 - i];
    }
    seq[rev_len] = '\0';
    *out_len = rev_len;

    free(reversed);
    free(digits);
    return seq;
}

static char *left_pad_dna_with_a(char *seq, int *len, int target_len)
{
    int pad_len;
    char *padded;

    if (target_len <= *len) return seq;

    pad_len = target_len - *len;
    MALLOC(padded, target_len + 1);
    memset(padded, 'A', pad_len);
    memcpy(padded + pad_len, seq, *len + 1);
    free(seq);
    *len = target_len;
    return padded;
}

static void clear_start_kmer_list(start_kmer_list_t *list)
{
    for (int i = 0; i < list->count; ++i) {
        free(list->items[i].kmer);
        list->items[i].kmer = 0;
    }
    list->count = 0;
    list->max_coverage = 0;
    list->limited = 0;
}

static int start_kmer_exists(start_kmer_list_t *list, const char *kmer)
{
    for (int i = 0; i < list->count; ++i) {
        if (strcmp(list->items[i].kmer, kmer) == 0) return 1;
    }
    return 0;
}

static void add_start_kmer_candidate(start_kmer_list_t *list, const char *kmer, int coverage)
{
    if (coverage <= 0) return;
    if (start_kmer_exists(list, kmer)) return;
    if (list->count >= Max_Index_Start_Kmers) {
        list->limited = 1;
        return;
    }

    list->items[list->count].kmer = copy_dna_slice(kmer, 0, (int)strlen(kmer));
    list->items[list->count].coverage = coverage;
    if (coverage > list->max_coverage) list->max_coverage = coverage;
    ++list->count;
}

static void collect_index_completions_recursive(start_kmer_list_t *list, char *candidate, int pos, int k, uint64_t mask, kc_c4x_t *h)
{
    static const char bases[4] = {'A', 'C', 'G', 'T'};

    if (list->count >= Max_Index_Start_Kmers) {
        list->limited = 1;
        return;
    }

    if (pos == k) {
        candidate[k] = '\0';
        add_start_kmer_candidate(list, candidate, kmer_string_coverage(candidate, k, mask, h));
        return;
    }

    for (int i = 0; i < 4; ++i) {
        candidate[pos] = bases[i];
        collect_index_completions_recursive(list, candidate, pos + 1, k, mask, h);
    }
}

static uint64_t dna_prefix_code(const char *prefix, int prefix_len)
{
    uint64_t code = 0;
    for (int i = 0; i < prefix_len; ++i) {
        code = (code << 2) | (uint64_t)seq_nt4_table[(uint8_t)prefix[i]];
    }
    return code;
}

static int kmer_has_prefix(uint64_t kmer, int k, uint64_t prefix_code, int prefix_len)
{
    int shift = (k - prefix_len) * 2;
    return (kmer >> shift) == prefix_code;
}

static void collect_index_starts_by_scan(start_kmer_list_t *list, kc_c4x_t *h, int k, const char *prefix, int prefix_len, uint64_t mask)
{
    uint64_t prefix_code = dna_prefix_code(prefix, prefix_len);
    char *seq;

    MALLOC(seq, k + 1);

    for (int j = 0; j < 1<<h->p; ++j) {
        kc_c4_t *g = h->h[j];
        khint_t kk;
        for (kk = 0; kk < kh_end(g); ++kk) {
            if (kh_exist(g, kk)) {
                uint64_t stored = kh_key(g, kk);
                int cov = (int)(stored & KC_MAX);
                uint64_t hash_key = ((stored >> KC_BITS) << h->p) | (uint64_t)j;
                uint64_t kmer = hash64i(hash_key, mask);

                if (cov <= 0) continue;

                if (kmer_has_prefix(kmer, k, prefix_code, prefix_len)) {
                    uint64_acgt(kmer, (unsigned char*)seq, (unsigned char)k);
                    seq[k] = '\0';
                    add_start_kmer_candidate(list, seq, cov);
                    if (list->count >= Max_Index_Start_Kmers) {
                        list->limited = 1;
                        goto done;
                    }
                }

                uint64_t rc_kmer = comp_rev(kmer, (unsigned char)k);
                if (rc_kmer != kmer && kmer_has_prefix(rc_kmer, k, prefix_code, prefix_len)) {
                    uint64_acgt(rc_kmer, (unsigned char*)seq, (unsigned char)k);
                    seq[k] = '\0';
                    add_start_kmer_candidate(list, seq, cov);
                    if (list->count >= Max_Index_Start_Kmers) {
                        list->limited = 1;
                        goto done;
                    }
                }
            }
        }
    }

done:
    free(seq);
}

static void collect_index_start_kmers(start_kmer_list_t *list, kc_c4x_t *h, int k, const char *prefix, int prefix_len, uint64_t mask)
{
    int missing = k - prefix_len;

    list->count = 0;
    list->max_coverage = 0;
    list->limited = 0;

    if (missing <= Max_Index_Enumerate_Bases) {
        char *candidate;
        MALLOC(candidate, k + 1);
        memcpy(candidate, prefix, prefix_len);
        collect_index_completions_recursive(list, candidate, prefix_len, k, mask, h);
        free(candidate);
    } else {
        collect_index_starts_by_scan(list, h, k, prefix, prefix_len, mask);
    }
}

static int seq_path_kmers(uint64_t *kms, int k, int len, const char *seq)
{
    int i, l, km_num = 0;
    uint64_t x[2], mask = (1ULL<<k*2) - 1, shift = (k - 1) * 2;
    for (i = l = 0, x[0] = x[1] = 0; i < len; ++i) {
        int c = seq_nt4_table[(uint8_t)seq[i]];
        if (c < 4) {
            x[0] = (x[0] << 2 | c) & mask;
            x[1] = x[1] >> 2 | (uint64_t)(3 - c) << shift;
            if (++l >= k) {
                kms[km_num++] = x[0] < x[1]? x[0] : x[1];
            }
        } else {
            l = 0;
            x[0] = x[1] = 0;
        }
    }
    return km_num;
}

static char *copy_string(const char *value)
{
    char *out;
    size_t len = strlen(value);
    MALLOC(out, len + 1);
    memcpy(out, value, len + 1);
    return out;
}

static void emit_file_array(int file_count, char **files)
{
    fprintf(stdout, "\"files\":[");
    for (int i = 0; i < file_count; ++i) {
        if (i) fputc(',', stdout);
        json_string(stdout, files[i]);
    }
    fprintf(stdout, "]");
}

static void emit_reference_metadata(FILE *fp, const reference_index_t *reference)
{
    if (reference == NULL) return;
    fprintf(fp, ",\"indexScope\":\"reference\",\"referenceFile\":");
    json_string(fp, reference->file);
    fprintf(fp, ",\"targetKmers\":%" PRIu64 ",\"globalNoiseAvailable\":false,\"unrestrictedQueriesAvailable\":false,",
            reference->target_keys);
    fprintf(fp, "\"bloom\":{\"backend\":\"bfc-blocked\",\"bytes\":%" PRIu64 ",\"bitsPerKey\":%d,\"hashes\":%d}",
            (uint64_t)1 << (reference->bloom->n_shift - 3), reference->bits_per_key, reference->bloom->n_hashes);
}

static uint64_t reference_observed_keys(kc_c4x_t *h)
{
    uint64_t total = 0;
    for (int j = 0; j < 1 << h->p; ++j) {
        kc_c4_t *g = h->h[j];
        for (khint_t i = 0; i < kh_end(g); ++i)
            if (kh_exist(g, i) && (kh_key(g, i) & KC_MAX)) ++total;
    }
    return total;
}

static void emit_summary_json(kc_c4x_t *h, int k, int n_thread, int read_len, int file_count, char **files, const reference_index_t *reference)
{
    fprintf(stdout, "{\"type\":\"summary\",\"k\":%d,\"threads\":%d,\"readLength\":%d,", k, n_thread, read_len);
    fprintf(stdout, "\"distinctKmers\":%" PRIu64 ",", reference ? reference_observed_keys(h) : kc_c4x_t_size(h, h->p));
    fprintf(stdout, "\"totalKmerCoverage\":%llu,", kc_c4x_total_abundance(h));
    emit_file_array(file_count, files);
    emit_reference_metadata(stdout, reference);
    fprintf(stdout, "}\n");
    fflush(stdout);
}

static void emit_ready_json(kc_c4x_t *h, int k, int n_thread, int read_len, int file_count, char **files, const reference_index_t *reference)
{
    fprintf(stdout, "{\"type\":\"ready\",\"mode\":\"interactive\",\"k\":%d,\"threads\":%d,\"readLength\":%d,", k, n_thread, read_len);
    fprintf(stdout, "\"distinctKmers\":%" PRIu64 ",\"totalKmerCoverage\":%llu,", reference ? reference_observed_keys(h) : kc_c4x_t_size(h, h->p), kc_c4x_total_abundance(h));
    emit_file_array(file_count, files);
    emit_reference_metadata(stdout, reference);
    fprintf(stdout, "}\n");
    fflush(stdout);
}

static void emit_help_json(const reference_index_t *reference)
{
    fprintf(stdout, "{\"type\":\"help\",\"commands\":[");
    json_string(stdout, "summary");
    fprintf(stdout, ",");
    json_string(stdout, "addFile <NGS file>");
    fprintf(stdout, ",");
    if (reference == NULL) {
        json_string(stdout, "kmer <ACGT...> [upstreamDepth] [downstreamDepth]");
        fprintf(stdout, ",");
        json_string(stdout, "index <decimalInteger> <baseLength> [upstreamDepth] [downstreamDepth]");
        fprintf(stdout, ",");
    }
    json_string(stdout, "sequence <ACGT...>");
    fprintf(stdout, ",");
    json_string(stdout, "sequenceSummary <ACGT...>");
    fprintf(stdout, ",");
    json_string(stdout, "batch <primerFront> <primerBack> <reference.fasta>");
    fprintf(stdout, ",");
    json_string(stdout, "decodability <primerFront> <indexLength> <pathLength> <config[,config...]> <reference.fasta>");
    fprintf(stdout, ",");
    json_string(stdout, "exit");
    fprintf(stdout, "]");
    emit_reference_metadata(stdout, reference);
    fprintf(stdout, "}\n");
    fflush(stdout);
}

static void emit_neighbor_array(const char *label, const char *query, int k, uint64_t mask, kc_c4x_t *h, int upstream, int *degree)
{
    static const char bases[4] = {'A', 'C', 'G', 'T'};
    char *neighbor;

    MALLOC(neighbor, k + 1);
    fprintf(stdout, "\"%s\":[", label);
    *degree = 0;
    for (int i = 0; i < 4; ++i) {
        if (upstream) {
            neighbor[0] = bases[i];
            memcpy(neighbor + 1, query, k - 1);
        } else {
            memcpy(neighbor, query + 1, k - 1);
            neighbor[k - 1] = bases[i];
        }
        neighbor[k] = '\0';

        uint64_t key = actgkmer_hashkey((unsigned char*)neighbor, (unsigned char)k);
        int cov = kmer_cov(key, mask, h);
        if (cov > 0) ++(*degree);

        if (i) fputc(',', stdout);
        fprintf(stdout, "{\"base\":\"%c\",\"kmer\":", bases[i]);
        json_string(stdout, neighbor);
        fprintf(stdout, ",\"coverage\":%d,\"present\":%s}", cov, cov > 0 ? "true" : "false");
    }
    fprintf(stdout, "]");
    free(neighbor);
}

static void build_neighbor_kmer(char *neighbor, const char *query, int k, char base, int upstream)
{
    if (upstream) {
        neighbor[0] = base;
        memcpy(neighbor + 1, query, k - 1);
    } else {
        memcpy(neighbor, query + 1, k - 1);
        neighbor[k - 1] = base;
    }
    neighbor[k] = '\0';
}

static int compare_branch_coverage(const void *a, const void *b)
{
    const kmer_branch_t *pa = (const kmer_branch_t*)a;
    const kmer_branch_t *pb = (const kmer_branch_t*)b;
    if (pa->coverage != pb->coverage) return pb->coverage - pa->coverage;
    return (int)pa->base - (int)pb->base;
}

static void load_neighbor_branches(kmer_branch_t branches[4], const char *query, int k, uint64_t mask, kc_c4x_t *h, int upstream)
{
    static const char bases[4] = {'A', 'C', 'G', 'T'};
    for (int i = 0; i < 4; ++i) {
        branches[i].base = bases[i];
        MALLOC(branches[i].kmer, k + 1);
        build_neighbor_kmer(branches[i].kmer, query, k, bases[i], upstream);
        uint64_t key = actgkmer_hashkey((unsigned char*)branches[i].kmer, (unsigned char)k);
        branches[i].coverage = kmer_cov(key, mask, h);
    }
    qsort(branches, 4, sizeof(kmer_branch_t), compare_branch_coverage);
}

static void free_neighbor_branches(kmer_branch_t branches[4])
{
    for (int i = 0; i < 4; ++i) {
        free(branches[i].kmer);
    }
}

static int clamp_tree_depth(int depth)
{
    if (depth < 0) return 0;
    if (depth > Max_Kmer_Tree_Depth) return Max_Kmer_Tree_Depth;
    return depth;
}

static void emit_kmer_branch_tree(const char *query, int k, uint64_t mask, kc_c4x_t *h, int upstream, int remaining_depth, int step)
{
    kmer_branch_t branches[4];
    int emitted = 0;

    fprintf(stdout, "[");
    if (remaining_depth <= 0) {
        fprintf(stdout, "]");
        return;
    }

    load_neighbor_branches(branches, query, k, mask, h, upstream);
    for (int i = 0; i < 4; ++i) {
        if (branches[i].coverage <= 0) continue;
        if (emitted++) fputc(',', stdout);
        fprintf(stdout, "{\"base\":\"%c\",\"kmer\":", branches[i].base);
        json_string(stdout, branches[i].kmer);
        fprintf(stdout, ",\"coverage\":%d,\"present\":true,\"step\":%d,\"children\":", branches[i].coverage, step);
        emit_kmer_branch_tree(branches[i].kmer, k, mask, h, upstream, remaining_depth - 1, step + 1);
        fprintf(stdout, "}");
    }
    free_neighbor_branches(branches);
    fprintf(stdout, "]");
}

static void emit_greedy_path_array(const char *label, const char *start, int k, uint64_t mask, kc_c4x_t *h, int upstream, int depth)
{
    char *current;
    char *canonical;
    int emitted = 0;

    MALLOC(current, k + 1);
    MALLOC(canonical, k + 1);
    memcpy(current, start, k);
    current[k] = '\0';

    fprintf(stdout, "\"%s\":[", label);
    for (int step = 1; step <= depth; ++step) {
        kmer_branch_t branches[4];
        load_neighbor_branches(branches, current, k, mask, h, upstream);
        if (branches[0].coverage <= 0) {
            free_neighbor_branches(branches);
            break;
        }

        canonical_kmer_string(branches[0].kmer, k, canonical);
        if (emitted++) fputc(',', stdout);
        fprintf(stdout, "{\"step\":%d,\"base\":\"%c\",\"kmer\":", step, branches[0].base);
        json_string(stdout, branches[0].kmer);
        fprintf(stdout, ",\"canonical\":");
        json_string(stdout, canonical);
        fprintf(stdout, ",\"coverage\":%d}", branches[0].coverage);

        memcpy(current, branches[0].kmer, k + 1);
        free_neighbor_branches(branches);
    }
    fprintf(stdout, "]");

    free(canonical);
    free(current);
}

static void emit_kmer_query_json(kc_c4x_t *h, int k, const char *query, int query_len, int upstream_depth, int downstream_depth)
{
    uint64_t mask = (1ULL<<k*2) - 1;
    char *left_anchor = copy_dna_slice(query, 0, k);
    char *right_anchor = copy_dna_slice(query, query_len - k, k);
    uint64_t left_key = actgkmer_hashkey((unsigned char*)left_anchor, (unsigned char)k);
    uint64_t right_key = actgkmer_hashkey((unsigned char*)right_anchor, (unsigned char)k);
    char *canonical;
    char *right_canonical;
    int in_degree = 0, out_degree = 0;
    int up_depth = clamp_tree_depth(upstream_depth);
    int down_depth = clamp_tree_depth(downstream_depth);
    int left_cov = kmer_cov(left_key, mask, h);
    int right_cov = kmer_cov(right_key, mask, h);
    int query_cov = left_cov;
    if (strcmp(left_anchor, right_anchor) != 0 && right_cov < query_cov) query_cov = right_cov;

    MALLOC(canonical, k + 1);
    MALLOC(right_canonical, k + 1);
    uint64_acgt(left_key, (unsigned char*)canonical, (unsigned char)k);
    canonical[k] = '\0';
    uint64_acgt(right_key, (unsigned char*)right_canonical, (unsigned char)k);
    right_canonical[k] = '\0';

    fprintf(stdout, "{\"type\":\"kmer\",\"query\":");
    json_string(stdout, query);
    fprintf(stdout, ",\"queryLength\":%d,\"truncated\":%s,\"leftAnchor\":", query_len, query_len > k ? "true" : "false");
    json_string(stdout, left_anchor);
    fprintf(stdout, ",\"rightAnchor\":");
    json_string(stdout, right_anchor);
    fprintf(stdout, ",\"canonical\":");
    json_string(stdout, canonical);
    fprintf(stdout, ",\"leftCanonical\":");
    json_string(stdout, canonical);
    fprintf(stdout, ",\"rightCanonical\":");
    json_string(stdout, right_canonical);
    fprintf(stdout, ",\"coverage\":%d,\"leftCoverage\":%d,\"rightCoverage\":%d,", query_cov, left_cov, right_cov);
    emit_neighbor_array("upstream", left_anchor, k, mask, h, 1, &in_degree);
    fprintf(stdout, ",");
    emit_neighbor_array("downstream", right_anchor, k, mask, h, 0, &out_degree);
    fprintf(stdout, ",\"inDegree\":%d,\"outDegree\":%d", in_degree, out_degree);
    fprintf(stdout, ",\"upstreamDepth\":%d,\"downstreamDepth\":%d,\"maxTreeDepth\":%d", up_depth, down_depth, Max_Kmer_Tree_Depth);
    fprintf(stdout, ",\"upstreamTree\":");
    emit_kmer_branch_tree(left_anchor, k, mask, h, 1, up_depth, 1);
    fprintf(stdout, ",\"downstreamTree\":");
    emit_kmer_branch_tree(right_anchor, k, mask, h, 0, down_depth, 1);
    fprintf(stdout, "}\n");
    fflush(stdout);

    free(right_canonical);
    free(canonical);
    free(right_anchor);
    free(left_anchor);
}

static void emit_index_start_json(kc_c4x_t *h, int k, uint64_t mask, const char *seed, int seed_len, const char *left_anchor, const char *right_anchor, int upstream_depth, int downstream_depth)
{
    char *left_canonical;
    char *right_canonical;
    int left_cov = kmer_string_coverage(left_anchor, k, mask, h);
    int right_cov = kmer_string_coverage(right_anchor, k, mask, h);
    int seed_cov = left_cov;

    if (strcmp(left_anchor, right_anchor) != 0 && right_cov < seed_cov) seed_cov = right_cov;

    MALLOC(left_canonical, k + 1);
    MALLOC(right_canonical, k + 1);
    canonical_kmer_string(left_anchor, k, left_canonical);
    canonical_kmer_string(right_anchor, k, right_canonical);

    fprintf(stdout, "{\"seed\":");
    json_string(stdout, seed);
    fprintf(stdout, ",\"seedLength\":%d,\"leftAnchor\":", seed_len);
    json_string(stdout, left_anchor);
    fprintf(stdout, ",\"rightAnchor\":");
    json_string(stdout, right_anchor);
    fprintf(stdout, ",\"canonical\":");
    json_string(stdout, left_canonical);
    fprintf(stdout, ",\"leftCanonical\":");
    json_string(stdout, left_canonical);
    fprintf(stdout, ",\"rightCanonical\":");
    json_string(stdout, right_canonical);
    fprintf(stdout, ",\"coverage\":%d,\"leftCoverage\":%d,\"rightCoverage\":%d,", seed_cov, left_cov, right_cov);
    emit_greedy_path_array("upstream", left_anchor, k, mask, h, 1, upstream_depth);
    fprintf(stdout, ",");
    emit_greedy_path_array("downstream", right_anchor, k, mask, h, 0, downstream_depth);
    fprintf(stdout, "}");

    free(right_canonical);
    free(left_canonical);
}

static void emit_index_query_json(kc_c4x_t *h, int k, const char *index_token, int base_length, int upstream_depth, int downstream_depth)
{
    uint64_t mask = (1ULL<<k*2) - 1;
    int decoded_len = 0;
    int encoded_len = 0;
    int padded = 0;
    char err[160];
    char *decoded = index_token_to_dna(index_token, &decoded_len, err, sizeof(err));
    int up_depth = clamp_tree_depth(upstream_depth);
    int down_depth = clamp_tree_depth(downstream_depth);

    if (decoded == 0) {
        emit_error_json(err);
        return;
    }

    encoded_len = decoded_len;
    if (decoded_len < base_length) {
        decoded = left_pad_dna_with_a(decoded, &decoded_len, base_length);
        padded = 1;
    }

    fprintf(stdout, "{\"type\":\"index\",\"index\":");
    json_string(stdout, index_token);
    fprintf(stdout, ",\"decoded\":");
    json_string(stdout, decoded);
    fprintf(stdout, ",\"encodedLength\":%d,\"targetLength\":%d,\"decodedLength\":%d,\"padded\":%s,\"k\":%d,\"completed\":%s,\"truncated\":%s", encoded_len, base_length, decoded_len, padded ? "true" : "false", k, decoded_len < k ? "true" : "false", decoded_len > k ? "true" : "false");
    fprintf(stdout, ",\"upstreamDepth\":%d,\"downstreamDepth\":%d,\"maxStartKmers\":%d", up_depth, down_depth, Max_Index_Start_Kmers);

    if (decoded_len >= k) {
        char *left_anchor = copy_dna_slice(decoded, 0, k);
        char *right_anchor = copy_dna_slice(decoded, decoded_len - k, k);
        fprintf(stdout, ",\"startCount\":1,\"reportedStarts\":1,\"startLimitReached\":false,\"starts\":[");
        emit_index_start_json(h, k, mask, decoded, decoded_len, left_anchor, right_anchor, up_depth, down_depth);
        fprintf(stdout, "]}\n");
        free(right_anchor);
        free(left_anchor);
    } else {
        start_kmer_list_t starts;
        collect_index_start_kmers(&starts, h, k, decoded, decoded_len, mask);
        fprintf(stdout, ",\"startCount\":%d,\"reportedStarts\":%d,\"maxStartCoverage\":%d,\"startLimitReached\":%s,\"starts\":[", starts.count, starts.count, starts.max_coverage, starts.limited ? "true" : "false");
        for (int i = 0; i < starts.count; ++i) {
            if (i) fputc(',', stdout);
            emit_index_start_json(h, k, mask, starts.items[i].kmer, k, starts.items[i].kmer, starts.items[i].kmer, up_depth, down_depth);
        }
        fprintf(stdout, "]");
        if (starts.count == 0) {
            fprintf(stdout, ",\"message\":");
            json_string(stdout, "No covered k-mer starts match the decoded index prefix");
        }
        fprintf(stdout, "}\n");
        clear_start_kmer_list(&starts);
    }

    fflush(stdout);
    free(decoded);
}

static double coverage_ratio(int a, int b)
{
    if (a >= b && b > 0) return (double)a / b;
    if (b > a && a > 0) return (double)b / a;
    if (a == 0 && b == 0) return 1.0;
    return 0.0;
}

static void write_sequence_result_json(FILE *fp, kc_c4x_t *h, int k, const char *seq, int len, const reference_index_t *reference)
{
    uint64_t mask = (1ULL<<k*2) - 1;
    int km_num = len - k + 1;
    uint64_t *kms;
    int *coverages;
    int observed = 0, missing = 0, min_cov = 0, max_cov = 0;
    long long cov_sum = 0;
    double max_ratio = 0.0;
    char *canonical;

    MALLOC(kms, km_num);
    MALLOC(coverages, km_num);
    MALLOC(canonical, k + 1);

    km_num = seq_path_kmers(kms, k, len, seq);
    for (int i = 0; i < km_num; ++i) {
        coverages[i] = kmer_cov(kms[i], mask, h);
        if (i == 0 || coverages[i] < min_cov) min_cov = coverages[i];
        if (i == 0 || coverages[i] > max_cov) max_cov = coverages[i];
        if (coverages[i] > 0) ++observed;
        else ++missing;
        cov_sum += coverages[i];
    }

    for (int i = 0; i + 1 < km_num; ++i) {
        double ratio = coverage_ratio(coverages[i], coverages[i + 1]);
        if (ratio > max_ratio) max_ratio = ratio;
    }

    fprintf(fp, "{\"type\":\"sequence\",\"length\":%d,\"k\":%d,\"kmerCount\":%d,", len, k, km_num);
    fprintf(fp, "\"observed\":%d,\"missing\":%d,\"complete\":%s,", observed, missing, missing == 0 ? "true" : "false");
    fprintf(fp, "\"minCoverage\":%d,\"maxCoverage\":%d,\"meanCoverage\":%.3f,\"maxAdjacentRatio\":%.3f,", min_cov, max_cov, km_num > 0 ? (double)cov_sum / km_num : 0.0, max_ratio);
    fprintf(fp, "\"coverages\":[");
    for (int i = 0; i < km_num; ++i) {
        if (i) fputc(',', fp);
        uint64_acgt(kms[i], (unsigned char*)canonical, (unsigned char)k);
        canonical[k] = '\0';
        fprintf(fp, "{\"position\":%d,\"kmer\":", i);
        json_string_n(fp, seq + i, k);
        fprintf(fp, ",\"canonical\":");
        json_string(fp, canonical);
        fprintf(fp, ",\"coverage\":%d}", coverages[i]);
    }
    fprintf(fp, "],\"ratios\":[");
    for (int i = 0; i + 1 < km_num; ++i) {
        if (i) fputc(',', fp);
        fprintf(fp, "{\"position\":%d,\"ratio\":%.3f}", i, coverage_ratio(coverages[i], coverages[i + 1]));
    }
    fprintf(fp, "]");
    emit_reference_metadata(fp, reference);
    fprintf(fp, "}");

    free(canonical);
    free(coverages);
    free(kms);
}

static void write_sequence_summary_json(FILE *fp, kc_c4x_t *h, int k, const char *seq, int len, const reference_index_t *reference)
{
    uint64_t mask = (1ULL<<k*2) - 1;
    int km_num = len - k + 1;
    uint64_t *kms;
    int *coverages;
    int observed = 0, missing = 0, min_cov = 0, max_cov = 0;
    long long cov_sum = 0;
    double max_ratio = 0.0;

    MALLOC(kms, km_num);
    MALLOC(coverages, km_num);

    km_num = seq_path_kmers(kms, k, len, seq);
    for (int i = 0; i < km_num; ++i) {
        coverages[i] = kmer_cov(kms[i], mask, h);
        if (i == 0 || coverages[i] < min_cov) min_cov = coverages[i];
        if (i == 0 || coverages[i] > max_cov) max_cov = coverages[i];
        if (coverages[i] > 0) ++observed;
        else ++missing;
        cov_sum += coverages[i];
    }

    for (int i = 0; i + 1 < km_num; ++i) {
        double ratio = coverage_ratio(coverages[i], coverages[i + 1]);
        if (ratio > max_ratio) max_ratio = ratio;
    }

    fprintf(fp, "{\"type\":\"sequenceSummary\",\"length\":%d,\"k\":%d,\"kmerCount\":%d,", len, k, km_num);
    fprintf(fp, "\"observed\":%d,\"missing\":%d,\"complete\":%s,", observed, missing, missing == 0 ? "true" : "false");
    fprintf(fp, "\"minCoverage\":%d,\"maxCoverage\":%d,\"meanCoverage\":%.3f,\"maxAdjacentRatio\":%.3f",
            min_cov, max_cov, km_num > 0 ? (double)cov_sum / km_num : 0.0, max_ratio);
    emit_reference_metadata(fp, reference);
    fprintf(fp, "}");

    free(coverages);
    free(kms);
}

static void emit_sequence_query_json(kc_c4x_t *h, int k, const char *seq, int len, const reference_index_t *reference)
{
    if (len < k) {
        emit_error_json("sequence length must be at least k");
        return;
    }

    if (reference && !reference_contains_sequence(h, k, seq, len)) {
        emit_error_json("sequence contains k-mers outside the indexed Bloom reference; coverage is unavailable");
        return;
    }
    write_sequence_result_json(stdout, h, k, seq, len, reference);
    fputc('\n', stdout);
    fflush(stdout);
}

static void emit_sequence_summary_query_json(kc_c4x_t *h, int k, const char *seq, int len, const reference_index_t *reference)
{
    if (len < k) {
        emit_error_json("sequence length must be at least k");
        return;
    }

    if (reference && !reference_contains_sequence(h, k, seq, len)) {
        emit_error_json("sequence contains k-mers outside the indexed Bloom reference; coverage is unavailable");
        return;
    }
    write_sequence_summary_json(stdout, h, k, seq, len, reference);
    fputc('\n', stdout);
    fflush(stdout);
}

static void emit_batch_query_json(kc_c4x_t *h, int k, const char *file, int primer_front, int primer_back, const reference_index_t *reference)
{
    gzFile fp;
    kseq_t *ks;
    int index = 0;
    int ok = 0;
    int skipped = 0;
    int errors = 0;
    int first = 1;

    if (file == 0 || *file == '\0') {
        emit_error_json("missing batch reference file");
        return;
    }

    fp = gzopen(file, "r");
    if (fp == 0) {
        fprintf(stdout, "{\"type\":\"batch\",\"file\":");
        json_string(stdout, file);
        fprintf(stdout, ",\"k\":%d,\"primerFront\":%d,\"primerBack\":%d,\"rows\":[", k, primer_front, primer_back);
        fprintf(stdout, "{\"index\":0,\"name\":\"\",\"rawLength\":0,\"analyzedLength\":0,\"status\":\"error\",\"message\":\"could not open reference file\"}],");
        fprintf(stdout, "\"total\":0,\"ok\":0,\"skipped\":0,\"errors\":1");
        emit_reference_metadata(stdout, reference);
        fprintf(stdout, "}\n");
        fflush(stdout);
        return;
    }

    ks = kseq_init(fp);
    fprintf(stdout, "{\"type\":\"batch\",\"file\":");
    json_string(stdout, file);
    fprintf(stdout, ",\"k\":%d,\"primerFront\":%d,\"primerBack\":%d,\"rows\":[", k, primer_front, primer_back);

    int read_status;
    while ((read_status = kseq_read(ks)) >= 0) {
        int raw_len = (int)ks->seq.l;
        int start = primer_front < raw_len ? primer_front : raw_len;
        int end = raw_len - primer_back;
        int analyzed_len;
        int invalid_offset = -1;
        const char *name = ks->name.s && ks->name.l > 0 ? ks->name.s : "";
        if (end < start) end = start;
        analyzed_len = end - start;
        for (int i = 0; i < analyzed_len; ++i) {
            unsigned char b = (unsigned char)ks->seq.s[start + i];
            if (seq_nt4_table[b] >= 4) {
                invalid_offset = i;
                break;
            }
        }

        if (!first) fputc(',', stdout);
        first = 0;

        fprintf(stdout, "{\"index\":%d,\"name\":", index);
        if (*name) json_string(stdout, name);
        else {
            char generated[32];
            snprintf(generated, sizeof(generated), "seq%d", index + 1);
            json_string(stdout, generated);
        }
        fprintf(stdout, ",\"rawLength\":%d,\"analyzedLength\":%d,", raw_len, analyzed_len);

        if (analyzed_len < k) {
            fprintf(stdout, "\"status\":\"skipped\",\"message\":\"shorter than k=%d after primer trim\"}", k);
            ++skipped;
        } else if (invalid_offset >= 0) {
            char message[96];
            snprintf(message, sizeof(message), "invalid DNA base '%c' at analyzed position %d", ks->seq.s[start + invalid_offset], invalid_offset + 1);
            fprintf(stdout, "\"status\":\"error\",\"message\":");
            json_string(stdout, message);
            fputc('}', stdout);
            ++errors;
        } else if (reference && !reference_contains_sequence(h, k, ks->seq.s + start, analyzed_len)) {
            fprintf(stdout, "\"status\":\"error\",\"message\":\"sequence contains k-mers outside the indexed Bloom reference; coverage is unavailable\"}");
            ++errors;
        } else {
            fprintf(stdout, "\"status\":\"ok\",\"summary\":");
            write_sequence_summary_json(stdout, h, k, ks->seq.s + start, analyzed_len, reference);
            fputc('}', stdout);
            ++ok;
        }
        ++index;
    }

    fprintf(stdout, "],\"total\":%d,\"ok\":%d,\"skipped\":%d,\"errors\":%d", index, ok, skipped, errors);
    /* Rows were streamed as they were read, so a truncated file is reported
     * alongside them rather than by discarding the rows already written. */
    const char *problem = sequence_input_error(fp, read_status, file);
    if (problem) {
        fprintf(stdout, ",\"inputError\":");
        json_string(stdout, problem);
    }
    emit_reference_metadata(stdout, reference);
    fprintf(stdout, "}\n");
    fflush(stdout);
    kseq_destroy(ks);
    gzclose(fp);
}

static void write_smkdkn_row(FILE *fp, double ratio, int cov, int total, int paths,
                             long long noise, long long exist, long long lost,
                             double sm, double kd)
{
    if (noise < 0) {
        fprintf(fp, "%.2f\t%d\t%d\t%d\tnan\t%lld\t%lld\t%f\t%f\tnan\n",
                ratio, cov, total, paths, exist, lost, sm, kd);
    } else if (exist == 0) {
        fprintf(fp, "%.2f\t%d\t%d\t%d\t%lld\t%lld\t%lld\t%f\t%f\tnan\n",
                ratio, cov, total, paths, noise, exist, lost, sm, kd);
    } else {
        fprintf(fp, "%.2f\t%d\t%d\t%d\t%lld\t%lld\t%lld\t%f\t%f\t%f\n",
                ratio, cov, total, paths, noise, exist, lost, sm, kd, (double)noise / exist);
    }
}

// Per-strand (max adjacent ratio, min coverage) pair, sorted by max_ratio so the
// ratio>1 branch of the grid can be answered by an incremental sweep instead of
// rescanning every strand for each (ratio, coverage) cell.
typedef struct { double max_ratio; int min_cov; } strand_rc_t;
static int cmp_strand_rc(const void *a, const void *b)
{
    double ra = ((const strand_rc_t *)a)->max_ratio;
    double rb = ((const strand_rc_t *)b)->max_ratio;
    return (ra < rb) ? -1 : (ra > rb) ? 1 : 0;
}

/* Designed-path coverage of every strand, held in memory so any number of decoder
 * configurations can be evaluated without touching the k-mer table again. */
typedef struct {
    int n, capacity, k, path_kmers, seed_kmer, needed_length;
    uint64_t mask;
    kc_c4x_t *h;
    char **names, **seqs;
    dq_failure_t *status;   /* DQ_OK, DQ_TOO_SHORT or DQ_INVALID_BASE */
    int *coverage;          /* n * path_kmers */
    int *successors;        /* n * 4 */
} dq_table_t;

typedef struct {
    dq_config_t config;
    long long decodable;
    long long failures[DQ_FAILURE_KINDS];
} dq_result_t;

static void dq_load_strand(void *data, long i, int tid)
{
    dq_table_t *t = (dq_table_t *)data;
    (void)tid;
    if (t->status[i] != DQ_OK) return;
    const char *seq = t->seqs[i] + t->seed_kmer;
    int *cov = t->coverage + i * t->path_kmers;
    int *next = t->successors + i * 4;
    uint64_t forward = 0;
    for (int j = 0; j < t->k; ++j)
        forward = (forward << 2 | seq_nt4_table[(uint8_t)seq[j]]) & t->mask;
    cov[0] = kmer_cov(min_hash_key(forward, (unsigned char)t->k), t->mask, t->h);
    for (int j = 1; j < t->path_kmers; ++j) {
        forward = (forward << 2 | seq_nt4_table[(uint8_t)seq[t->k + j - 1]]) & t->mask;
        cov[j] = kmer_cov(min_hash_key(forward, (unsigned char)t->k), t->mask, t->h);
    }
    for (int b = 0; b < 4; ++b) {
        uint64_t successor = (forward << 2 | (uint64_t)b) & t->mask;
        next[b] = kmer_cov(min_hash_key(successor, (unsigned char)t->k), t->mask, t->h);
    }
}

static void dq_table_free(dq_table_t *t)
{
    for (int i = 0; i < t->n; ++i) {
        free(t->names[i]);
        free(t->seqs[i]);
    }
    free(t->names);
    free(t->seqs);
    free(t->status);
    free(t->coverage);
    free(t->successors);
    memset(t, 0, sizeof(*t));
}

/* Returns 0; -1 when the reference cannot be opened; -2 with $err set when it is
 * truncated or malformed, in which case the table is freed. */
static int dq_table_load(dq_table_t *t, kc_c4x_t *h, int k, const char *file,
                         int primer_front, int index_len, int path_len, int n_thread,
                         char *err, size_t err_size)
{
    int read_status;
    memset(t, 0, sizeof(*t));
    gzFile fp = gzopen(file, "r");
    if (fp == 0) return -1;
    kseq_t *ks = kseq_init(fp);
    t->k = k;
    t->h = h;
    t->mask = (1ULL << k * 2) - 1;
    t->path_kmers = path_len + 1;
    t->seed_kmer = primer_front + index_len - k;
    t->needed_length = primer_front + index_len + path_len;
    while ((read_status = kseq_read(ks)) >= 0) {
        if (t->n == t->capacity) {
            t->capacity = t->capacity ? t->capacity * 2 : 1024;
            REALLOC(t->names, t->capacity);
            REALLOC(t->seqs, t->capacity);
            REALLOC(t->status, t->capacity);
        }
        int n = t->n++;
        char generated[32];
        snprintf(generated, sizeof(generated), "seq%d", n + 1);
        t->names[n] = strdup(ks->name.l > 0 ? ks->name.s : generated);
        t->seqs[n] = strdup(ks->seq.s);
        t->status[n] = DQ_OK;
        if ((int)ks->seq.l < t->needed_length) {
            t->status[n] = DQ_TOO_SHORT;
            continue;
        }
        for (int j = t->seed_kmer; j < t->needed_length; ++j)
            if (seq_nt4_table[(uint8_t)ks->seq.s[j]] >= 4) {
                t->status[n] = DQ_INVALID_BASE;
                break;
            }
    }
    const char *problem = sequence_input_error(fp, read_status, file);
    if (problem) snprintf(err, err_size, "could not read strand file %s: %s after %d records", file, problem, t->n);
    kseq_destroy(ks);
    gzclose(fp);
    if (problem) {
        dq_table_free(t);
        return -2;
    }
    if (t->n > 0) {
        MALLOC(t->coverage, (size_t)t->n * t->path_kmers);
        MALLOC(t->successors, (size_t)t->n * 4);
        kt_for(n_thread, dq_load_strand, t, t->n);
    }
    return 0;
}

static dq_verdict_t dq_table_verdict(const dq_table_t *t, int i, const dq_config_t *config)
{
    if (t->status[i] != DQ_OK) {
        dq_verdict_t verdict = {t->status[i], -1};
        return verdict;
    }
    return dq_evaluate(t->coverage + (size_t)i * t->path_kmers, t->path_kmers, t->seed_kmer,
                       t->successors + (size_t)i * 4, config);
}

static void dq_tally(const dq_table_t *t, dq_result_t *result)
{
    for (int i = 0; i < t->n; ++i) {
        dq_failure_t kind = dq_table_verdict(t, i, &result->config).kind;
        ++result->failures[kind];
        if (kind == DQ_OK) ++result->decodable;
    }
}

/* Spec: cutoff:ratio[:kmer+kmer|-[:extra|noextra]]. Returns 0, or -1 with err set. */
static int dq_parse_config(const char *spec, dq_config_t *config, const dq_config_t *defaults,
                           char *err, size_t err_size)
{
    char *end;
    *config = *defaults;
    errno = 0;
    long cutoff = strtol(spec, &end, 10);
    if (errno || end == spec || *end != ':' || cutoff < 0 || cutoff >= KC_MAX) {
        snprintf(err, err_size, "invalid decoder config '%s': expected cutoff:ratio", spec);
        return -1;
    }
    config->cutoff = (int)cutoff;
    const char *p = end + 1;
    double ratio = strtod(p, &end);
    if (end == p || !(ratio >= 1.0) || (*end && *end != ':')) {
        snprintf(err, err_size, "invalid decoder config '%s': ratio must be at least 1", spec);
        return -1;
    }
    config->ratio = ratio;
    p = end;
    if (*p == ':') {
        ++p;
        config->n_waive = 0;
        if (*p == '-') ++p;
        else if (*p != ':' && *p != '\0') for (;;) {
            long kmer = strtol(p, &end, 10);
            if (end == p || kmer < 0 || config->n_waive == DQ_MAX_WAIVE) {
                snprintf(err, err_size, "invalid waived k-mers in decoder config '%s'", spec);
                return -1;
            }
            config->waive[config->n_waive++] = (int)kmer;
            p = end;
            if (*p != '+') break;
            ++p;
        }
    }
    if (*p == ':') {
        ++p;
        if (strcmp(p, "extra") == 0) config->extra_step = 1;
        else if (strcmp(p, "noextra") == 0) config->extra_step = 0;
        else {
            snprintf(err, err_size, "decoder config '%s' must end in extra or noextra", spec);
            return -1;
        }
    } else if (*p) {
        snprintf(err, err_size, "invalid decoder config '%s'", spec);
        return -1;
    }
    return 0;
}

static int dq_check_layout(int k, int primer_front, int index_len, int path_len, char *err, size_t err_size)
{
    if (primer_front < 0 || index_len < 0 || path_len < 1 ||
        primer_front > INT_MAX / 4 || index_len > INT_MAX / 4 || path_len > INT_MAX / 4) {
        snprintf(err, err_size, "primer, index and path lengths are out of range");
        return -1;
    }
    if (primer_front + index_len < k) {
        snprintf(err, err_size, "primer + index length (%d) must be at least k (%d) to place the seed k-mer",
                 primer_front + index_len, k);
        return -1;
    }
    return 0;
}

static void dq_write_json(FILE *fp, const dq_table_t *t, const dq_result_t *results, int n_results,
                          const char *file, int primer_front, int index_len, int path_len, int rows)
{
    fprintf(fp, "{\"type\":\"decodability\",\"file\":");
    json_string(fp, file);
    fprintf(fp, ",\"k\":%d,\"primerFront\":%d,\"indexLength\":%d,\"pathLength\":%d,\"seedKmer\":%d,\"pathKmers\":%d,\"total\":%d,\"configs\":[",
            t->k, primer_front, index_len, path_len, t->seed_kmer, t->path_kmers, t->n);
    for (int c = 0; c < n_results; ++c) {
        const dq_result_t *r = &results[c];
        if (c) fputc(',', fp);
        fprintf(fp, "{\"cutoff\":%d,\"ratio\":%g,\"extraStep\":%s,\"waive\":[", r->config.cutoff, r->config.ratio,
                r->config.extra_step ? "true" : "false");
        for (int w = 0; w < r->config.n_waive; ++w) fprintf(fp, "%s%d", w ? "," : "", r->config.waive[w]);
        fprintf(fp, "],\"decodable\":%lld,\"failures\":{", r->decodable);
        for (int kind = 1; kind < DQ_FAILURE_KINDS; ++kind)
            fprintf(fp, "%s\"%s\":%lld", kind > 1 ? "," : "", dq_failure_names[kind], r->failures[kind]);
        fprintf(fp, "}}");
    }
    fprintf(fp, "]");

    /* Where the primary configuration's ratio test fails first. A position holding
     * a large share of these is a coverage step, not noise. */
    long long ratio_failures = 0;
    long long *at;
    int width = t->seed_kmer + t->path_kmers + 1;
    CALLOC(at, width);
    for (int i = 0; n_results > 0 && i < t->n; ++i) {
        dq_verdict_t v = dq_table_verdict(t, i, &results[0].config);
        if ((v.kind == DQ_RATIO_DROP || v.kind == DQ_RATIO_RISE) && v.position >= 0 && v.position < width) {
            ++at[v.position];
            ++ratio_failures;
        }
    }
    fprintf(fp, ",\"ratioFailures\":%lld,\"ratioHotspots\":[", ratio_failures);
    int first_hotspot = 1;
    for (int pos = 0; pos < width; ++pos) {
        if (ratio_failures == 0 || at[pos] * 10 < ratio_failures) continue;
        fprintf(fp, "%s{\"kmer\":%d,\"count\":%lld,\"fraction\":%.4f}", first_hotspot ? "" : ",", pos, at[pos],
                (double)at[pos] / ratio_failures);
        first_hotspot = 0;
    }
    fprintf(fp, "]");
    free(at);

    if (rows && n_results > 0) {
        fprintf(fp, ",\"rows\":[");
        for (int i = 0; i < t->n; ++i) {
            dq_verdict_t v = dq_table_verdict(t, i, &results[0].config);
            if (i) fputc(',', fp);
            fprintf(fp, "{\"name\":");
            json_string(fp, t->names[i]);
            fprintf(fp, ",\"failure\":\"%s\",\"position\":%d}", dq_failure_names[v.kind], v.position);
        }
        fprintf(fp, "]");
    }
}

/* Kernel form: decodability <front> <index> <path> <cfg[,cfg...]> <reference>. Each
 * config may be cutoff:ratio[:waive[:extra|noextra]]; the first one fills rows. */
static void emit_decodability_query_json(kc_c4x_t *h, int k, int n_thread, char *arg, const reference_index_t *reference)
{
    int primer_front = 0, index_len = 0, path_len = 0;
    char err[256];
    char *cursor = arg;
    if (!parse_unbounded_nonnegative_int_token(&cursor, 0, &primer_front) ||
        !parse_unbounded_nonnegative_int_token(&cursor, 0, &index_len) ||
        !parse_unbounded_nonnegative_int_token(&cursor, 0, &path_len)) {
        emit_error_json("decodability needs <primerFront> <indexLength> <pathLength> <configs> <reference>");
        return;
    }
    cursor = trim_left(cursor);
    char *configs = cursor;
    while (*cursor && !isspace((unsigned char)*cursor)) ++cursor;
    if (*cursor == '\0') {
        emit_error_json("decodability needs <primerFront> <indexLength> <pathLength> <configs> <reference>");
        return;
    }
    *cursor++ = '\0';
    char *file = trim_left(cursor);
    trim_right(file);
    if (dq_check_layout(k, primer_front, index_len, path_len, err, sizeof(err)) != 0) {
        emit_error_json(err);
        return;
    }

    int n_results = 1;
    for (const char *p = configs; *p; ++p) n_results += *p == ',';
    dq_result_t *results;
    CALLOC(results, n_results);
    dq_config_t defaults = {1, 2.55, 1, 0, {0}};
    int parsed = 0;
    for (char *spec = strtok(configs, ","); spec; spec = strtok(NULL, ",")) {
        if (dq_parse_config(spec, &results[parsed].config, &defaults, err, sizeof(err)) != 0) {
            emit_error_json(err);
            free(results);
            return;
        }
        if (reference && results[parsed].config.extra_step) {
            emit_error_json("the extra walk step needs off-path coverage, which a Bloom reference index does not hold; use noextra");
            free(results);
            return;
        }
        ++parsed;
    }

    dq_table_t table;
    char load_err[COUNT_ERROR_SIZE];
    int loaded = dq_table_load(&table, h, k, file, primer_front, index_len, path_len, n_thread,
                               load_err, sizeof(load_err));
    if (loaded != 0) {
        emit_error_json(loaded == -1 ? "could not open decodability reference file" : load_err);
        free(results);
        return;
    }
    for (int c = 0; c < parsed; ++c) dq_tally(&table, &results[c]);
    dq_write_json(stdout, &table, results, parsed, file, primer_front, index_len, path_len, 1);
    emit_reference_metadata(stdout, reference);
    fprintf(stdout, "}\n");
    fflush(stdout);
    dq_table_free(&table);
    free(results);
}

static int run_interactive_kernel(int argc, char *argv[], int first_file, int k, int p, int block_size, int n_thread, int read_len,
                                  kc_c4x_t *h, const reference_index_t *reference)
{
    char *line = 0;
    size_t line_cap = 0;
    ssize_t line_len;
    int file_count = argc - first_file;
    int file_cap = file_count < 4 ? 4 : file_count + 4;
    char **loaded_files;

    if (file_count < 1) {
        fprintf(stderr, "Error: interactive mode requires at least one NGS FASTA/FASTQ file\n");
        return 1;
    }
    if (k < 1 || k > 31) {
        fprintf(stderr, "Error: k-mer size must be in [1, 31] for the uint64_t k-mer index\n");
        return 1;
    }

    MALLOC(loaded_files, file_cap);
    for (int i = 0; i < file_count; ++i) {
        loaded_files[i] = copy_string(argv[first_file + i]);
    }

    {
        char count_err[COUNT_ERROR_SIZE];
        if (count_files_into(argv + first_file, file_count, &h, k, p, block_size, n_thread, read_len, reference,
                             count_err, sizeof(count_err)) != COUNT_OK) {
            /* The JSON line lets a client show the reason instead of an exit code. */
            fprintf(stderr, "Error: %s\n", count_err);
            emit_error_json(count_err);
            c4x_destroy(h);
            for (int i = 0; i < file_count; ++i) free(loaded_files[i]);
            free(loaded_files);
            return 1;
        }
    }

    emit_ready_json(h, k, n_thread, read_len, file_count, loaded_files, reference);

    while ((line_len = getline(&line, &line_cap, stdin)) >= 0) {
        char *cmd;
        char *arg;
        char err[160];
        int seq_len = 0;
        char *seq = 0;

        (void)line_len;
        trim_right(line);
        cmd = trim_left(line);
        if (*cmd == '\0') continue;

        arg = cmd;
        while (*arg && !isspace((unsigned char)*arg)) ++arg;
        if (*arg) {
            *arg++ = '\0';
            arg = trim_left(arg);
        }

        if (command_equals(cmd, "exit") || command_equals(cmd, "quit")) {
            fprintf(stdout, "{\"type\":\"bye\"}\n");
            fflush(stdout);
            break;
        } else if (command_equals(cmd, "help")) {
            emit_help_json(reference);
        } else if (command_equals(cmd, "summary")) {
            emit_summary_json(h, k, n_thread, read_len, file_count, loaded_files, reference);
        } else if (command_equals(cmd, "addFile") || command_equals(cmd, "add") || command_equals(cmd, "countFile")) {
            char *file_arg = trim_left(arg);
            trim_right(file_arg);
            if (*file_arg == '\0') {
                emit_error_json("addFile requires an NGS FASTA/FASTQ file path");
            } else {
                char count_err[COUNT_ERROR_SIZE];
                count_status_t status = count_file_into(file_arg, &h, k, p, block_size, n_thread, read_len, reference,
                                                        file_count + 1, count_err, sizeof(count_err));
                if (status == COUNT_OPEN_FAILED) {
                    emit_error_json(count_err);
                } else if (status == COUNT_READ_FAILED) {
                    /* The records before the error are already in the index and
                     * cannot be taken out again without recounting. */
                    size_t used = strlen(count_err);
                    snprintf(count_err + used, sizeof(count_err) - used,
                             "; the reads before the error were added to the index, so restart the kernel without this file");
                    fprintf(stderr, "Error: %s\n", count_err);
                    emit_error_json(count_err);
                } else {
                    if (file_count == file_cap) {
                        file_cap = file_cap < 4 ? 4 : file_cap + (file_cap >> 1);
                        REALLOC(loaded_files, file_cap);
                    }
                    loaded_files[file_count++] = copy_string(file_arg);
                    emit_summary_json(h, k, n_thread, read_len, file_count, loaded_files, reference);
                }
            }
        } else if (reference && (command_equals(cmd, "kmer") || command_equals(cmd, "index"))) {
            emit_error_json("graph queries are unavailable in Bloom reference mode; use a reference sequence query or restart in full mode");
        } else if (command_equals(cmd, "kmer")) {
            char *depth_arg = arg;
            int upstream_depth = 1;
            int downstream_depth = 1;
            while (*depth_arg && !isspace((unsigned char)*depth_arg)) ++depth_arg;
            if (*depth_arg) {
                *depth_arg++ = '\0';
                depth_arg = trim_left(depth_arg);
            }
            seq = normalize_dna_arg(arg, &seq_len, err, sizeof(err));
            if (seq == 0) {
                emit_error_json(err);
            } else if (seq_len < k) {
                snprintf(err, sizeof(err), "kmer query length is %d, but k is %d", seq_len, k);
                emit_error_json(err);
            } else if (!parse_nonnegative_int_token(&depth_arg, 1, &upstream_depth)) {
                emit_error_json("upstream depth must be a non-negative integer");
            } else if (!parse_nonnegative_int_token(&depth_arg, upstream_depth, &downstream_depth)) {
                emit_error_json("downstream depth must be a non-negative integer");
            } else {
                emit_kmer_query_json(h, k, seq, seq_len, upstream_depth, downstream_depth);
            }
            free(seq);
        } else if (command_equals(cmd, "index")) {
            char *depth_arg = arg;
            char *index_token = arg;
            int base_length = k;
            int upstream_depth = 1;
            int downstream_depth = 1;
            while (*depth_arg && !isspace((unsigned char)*depth_arg)) ++depth_arg;
            if (*depth_arg) {
                *depth_arg++ = '\0';
                depth_arg = trim_left(depth_arg);
            }
            if (!parse_positive_int_token(&depth_arg, k, &base_length)) {
                emit_error_json("index base length must be a positive integer no greater than 300");
            } else if (!parse_nonnegative_int_token(&depth_arg, 1, &upstream_depth)) {
                emit_error_json("upstream depth must be a non-negative integer");
            } else if (!parse_nonnegative_int_token(&depth_arg, upstream_depth, &downstream_depth)) {
                emit_error_json("downstream depth must be a non-negative integer");
            } else {
                emit_index_query_json(h, k, index_token, base_length, upstream_depth, downstream_depth);
            }
        } else if (command_equals(cmd, "batch")) {
            int primer_front = 0;
            int primer_back = 0;
            char *file_arg = arg;
            if (!parse_unbounded_nonnegative_int_token(&file_arg, 0, &primer_front)) {
                emit_error_json("batch front primer length must be a non-negative integer");
            } else if (!parse_unbounded_nonnegative_int_token(&file_arg, 0, &primer_back)) {
                emit_error_json("batch back primer length must be a non-negative integer");
            } else {
                file_arg = trim_left(file_arg);
                trim_right(file_arg);
                emit_batch_query_json(h, k, file_arg, primer_front, primer_back, reference);
            }
        } else if (command_equals(cmd, "decodability")) {
            emit_decodability_query_json(h, k, n_thread, arg, reference);
        } else if (command_equals(cmd, "sequenceSummary") || command_equals(cmd, "seqSummary") || command_equals(cmd, "summarySequence")) {
            seq = normalize_dna_arg(arg, &seq_len, err, sizeof(err));
            if (seq == 0) {
                emit_error_json(err);
            } else if (seq_len < k) {
                snprintf(err, sizeof(err), "sequence length is %d, but k is %d", seq_len, k);
                emit_error_json(err);
            } else {
                emit_sequence_summary_query_json(h, k, seq, seq_len, reference);
            }
            free(seq);
        } else if (command_equals(cmd, "sequence") || command_equals(cmd, "seq") || command_equals(cmd, "path")) {
            seq = normalize_dna_arg(arg, &seq_len, err, sizeof(err));
            if (seq == 0) {
                emit_error_json(err);
            } else if (seq_len < k) {
                snprintf(err, sizeof(err), "sequence length is %d, but k is %d", seq_len, k);
                emit_error_json(err);
            } else {
                emit_sequence_query_json(h, k, seq, seq_len, reference);
            }
            free(seq);
        } else {
            snprintf(err, sizeof(err), "unknown command '%s'; use help for supported commands", cmd);
            emit_error_json(err);
        }
    }

    free(line);
    for (int i = 0; i < file_count; ++i) free(loaded_files[i]);
    free(loaded_files);
    c4x_destroy(h);
    return 0;
}

typedef struct {
    dstoreqc_analysis_options_t input;
    int min_cov, max_cov, skip_ratios;
    double ratio, ratio_limit, ratio_step;
    const char *output_prefix;
    int bloom, bloom_bits, bloom_bits_set;
    const char *bloom_reference;
} analyzer_options_t;

dstoreqc_analysis_options_t dstoreqc_analysis_defaults(void)
{
    return (dstoreqc_analysis_options_t){NULL, 0, NULL, 31, 3, 200, 0};
}

static int analyzer_execute(const analyzer_options_t *options, int interactive, FILE *out);

static int analyzer_command(int argc, char *argv[], int interactive)
{
    int c, k = 31, n_thread = 3, read_len = 200, help = 0;
    int min_cov_cut = 0, max_cov_cut = 0, skip_ratios = 0;
    int bloom_enabled = 0, bloom_bits = 16, bloom_bits_set = 0;
    const char *bloom_reference = NULL;
    double max_cov_ratio = 0.0, max_R = 0.0, step_size = 0.20;
    const char *output_prefix = NULL;

    static const ko_longopt_t long_options[] = {
        {"help", 0, 'h'},
        {"bloom", 0, 300},
        {"bloom-reference", 1, 301},
        {"bloom-bits", 1, 302},
        {0, 0, 0}
    };
    ketopt_t o = KETOPT_INIT;
    while ((c = ketopt(&o, argc, argv, 1, interactive ? "hk:t:L:" : "hk:t:c:C:L:o:r:s:R:I:", long_options)) >= 0) {
        if (c == '?' || c == ':') {
            fprintf(stderr, "Error: unknown option or missing option argument\n");
            return 1;
        }
        if (c == 300) {
            if (o.arg != NULL) { fprintf(stderr, "Error: --bloom takes no argument\n"); return 1; }
            bloom_enabled = 1;
        } else if (c == 301) {
            bloom_reference = o.arg;
        } else if (c == 302) {
            char *end;
            errno = 0;
            long parsed = strtol(o.arg, &end, 10);
            if (errno || end == o.arg || *end || parsed < 4 || parsed > 64) {
                fprintf(stderr, "Error: --bloom-bits must be an integer in [4, 64]\n");
                return 1;
            }
            bloom_bits = (int)parsed;
            bloom_bits_set = 1;
        }
        if (c == 'h') help = 1;
        if (c == 'k') k = atoi(o.arg);
        else if (c == 't') n_thread = atoi(o.arg);
        else if (c == 'c') min_cov_cut = atoi(o.arg);
        else if (c == 'C') max_cov_cut = atoi(o.arg);
        else if (c == 'L') read_len = atoi(o.arg);
        else if (c == 'o') output_prefix = o.arg;
        else if (c == 'r') max_cov_ratio = atof(o.arg);
        else if (c == 's') skip_ratios = atoi(o.arg);
        else if (c == 'R') max_R = atof(o.arg);
        else if (c == 'I') step_size = atof(o.arg);
    }
    if (help || (interactive && argc - o.ind < 1) || (!interactive && argc - o.ind < 2)) {
        FILE *usage_out = help ? stdout : stderr;
        fprintf(usage_out, "Usage: dstoreqc %s [options] %s\n",
                interactive ? "kernel" : "analyze",
                interactive ? "<reads.fa/fq[.gz]> ..." : "<reference.fa> <reads.fa/fq[.gz]> ...");
        fprintf(usage_out, "Options:\n");
        fprintf(usage_out, "  -h, --help show this help\n");
        fprintf(usage_out, "  -k INT     k-mer size [%d]\n", k);
        fprintf(usage_out, "  -t INT     number of threads [%d]\n", n_thread);
        fprintf(usage_out, "  -L INT     Maximal read length for k-mer counting [%d]\n", read_len);
        if (!interactive) {
            fprintf(usage_out, "  -r FLOAT   Maximum coverage ratio [%.1f] (0 = no limitation)\n", max_cov_ratio);
            fprintf(usage_out, "  -R FLOAT   Upper bound for ratio range iteration [%.1f]\n", max_R);
            fprintf(usage_out, "  -I FLOAT   Step size for ratio iteration [%.2f]\n", step_size);
            fprintf(usage_out, "  -c INT     min_cov_cut [%d]\n", min_cov_cut);
            fprintf(usage_out, "  -C INT     max_cov_cut [%d]\n", max_cov_cut);
            fprintf(usage_out, "  -o STR     output prefix for additional files [none]\n");
            fprintf(usage_out, "  -s INT     Number of initial ratio values to ignore [%d]\n", skip_ratios);
        }
        fprintf(usage_out, "  --bloom                 count reference k-mers only (default: off); Noise/Kn and graph queries unavailable\n");
        if (interactive) fprintf(usage_out, "  --bloom-reference FILE  reference FASTA/FASTQ required with --bloom\n");
        fprintf(usage_out, "  --bloom-bits INT        minimum allocated filter bits per target key [16], range 4-64\n");
        
        fprintf(usage_out, "\n");
        return help ? 0 : 1;
    }

    analyzer_options_t options = {0};
    options.input = dstoreqc_analysis_defaults();
    options.input.k = k;
    options.input.threads = n_thread;
    options.input.read_length = read_len;
    options.input.reference = interactive ? NULL : argv[o.ind];
    options.input.read_count = argc - o.ind - (interactive ? 0 : 1);
    options.input.reads = argv + o.ind + (interactive ? 0 : 1);
    options.min_cov = min_cov_cut;
    options.max_cov = max_cov_cut;
    options.skip_ratios = skip_ratios;
    options.ratio = max_cov_ratio;
    options.ratio_limit = max_R;
    options.ratio_step = step_size;
    options.output_prefix = output_prefix;
    options.bloom = bloom_enabled;
    options.bloom_bits = bloom_bits;
    options.bloom_bits_set = bloom_bits_set;
    options.bloom_reference = bloom_reference;
    return analyzer_execute(&options, interactive, stdout);
}

static int analyzer_execute(const analyzer_options_t *options, int interactive, FILE *out)
{
    int i, k = options->input.k, p = KC_BITS, block_size = 10000000;
    int n_thread = options->input.threads, read_len = options->input.read_length;
    int primer_len = options->input.primer_length;
    int read_count = options->input.read_count;
    char **reads = options->input.reads;
    const char *reference_file = options->input.reference;
    int min_cov_cut = options->min_cov, max_cov_cut = options->max_cov;
    int skip_ratios = options->skip_ratios;
    double max_cov_ratio = options->ratio, max_R = options->ratio_limit, step_size = options->ratio_step;
    const char *output_prefix = options->output_prefix;
    int bloom_enabled = options->bloom, bloom_bits = options->bloom_bits;
    int bloom_bits_set = options->bloom_bits_set;
    const char *bloom_reference = options->bloom_reference;
    reference_index_t reference = {0};

    if (read_count < 1 || !reads || (!interactive && !reference_file) || primer_len < 0 || primer_len > INT_MAX / 2) {
        fprintf(stderr, "Error: analysis requires reference/reads and a valid primer length\n");
        return 1;
    }
    if (!bloom_enabled && (bloom_reference || bloom_bits_set)) {
        fprintf(stderr, "Error: --bloom-reference and --bloom-bits require --bloom\n");
        return 1;
    }
    if (bloom_enabled && interactive && (!bloom_reference || !*bloom_reference)) {
        fprintf(stderr, "Error: kernel --bloom requires --bloom-reference FILE\n");
        return 1;
    }
    if (bloom_enabled && !interactive && bloom_reference) {
        fprintf(stderr, "Error: standalone --bloom uses the positional strand file, not --bloom-reference\n");
        return 1;
    }

    if (k < 1 || k > 31) {
        fprintf(stderr, "Error: -k must be between 1 and 31 (got %d)\n", k);
        return 1;
    }
    if (n_thread < 1) {
        fprintf(stderr, "Error: -t must be at least 1 (got %d)\n", n_thread);
        return 1;
    }
    if (!interactive && step_size <= 0.0) {
        fprintf(stderr, "Error: -I step size must be positive (got %g)\n", step_size);
        return 1;
    }

    kc_c4x_t *h = NULL;
    const reference_index_t *ref = NULL;
    if (bloom_enabled) {
        h = load_reference_index(interactive ? bloom_reference : reference_file, k, p, bloom_bits, &reference);
        if (h == NULL) return 1;
        ref = &reference;
    }
    if (interactive) {
        int result = run_interactive_kernel(read_count, reads, 0, k, p, block_size, n_thread, read_len, h, ref);
        bfc_bf_destroy(reference.bloom);
        return result;
    }

    if(max_cov_cut < min_cov_cut){max_cov_cut = min_cov_cut;}

    fprintf(out, ">> Settings:\nk-mer size = %d\n", k);
    fprintf(out, "Read length = %d\n", read_len);
    fprintf(out, "Maximum coverage ratio = %.1f\n", max_cov_ratio);
    fprintf(out, "Ignore initial ratios = %d\n", skip_ratios);
    fprintf(out, "Upper bound for ratio range iteration = %.1f\n", max_R);
    if (ref) {
        fprintf(out, "Index scope = reference; global Noise/Kn unavailable (nan)\n");
        fprintf(out, "Bloom target keys = %" PRIu64 "; filter bytes = %" PRIu64 "; bits per key >= %d\n",
                reference.target_keys, (uint64_t)1 << (reference.bloom->n_shift - 3), bloom_bits);
    }
   
    {
        char count_err[COUNT_ERROR_SIZE];
        if (count_files_into(reads, read_count, &h, k, p, block_size, n_thread, read_len, ref,
                             count_err, sizeof(count_err)) != COUNT_OK) {
            fprintf(stderr, "Error: %s\n", count_err);
            c4x_destroy(h);
            bfc_bf_destroy(reference.bloom);
            return 1;
        }
    }

    // Open coverage details file if output prefix is provided
    FILE *cov_details_fp = NULL;
    FILE *cov_ratios_fp = NULL;
    FILE *ratio_ranges_fp = NULL;
    FILE *smkdkn_fp = NULL;
    if (output_prefix != NULL) {
        size_t prefix_len = strlen(output_prefix);
        size_t max_ext_len = 12; // Longest extension is ".cov_details"
        
        // Open coverage details file
        char *filename;
        MALLOC(filename, prefix_len + max_ext_len + 1);
        
        snprintf(filename, prefix_len + max_ext_len + 1, "%s.cov_details", output_prefix);
        cov_details_fp = fopen(filename, "w");
        if (cov_details_fp == NULL) {
            fprintf(stderr, "Error: Could not open file %s for writing\n", filename);
        } else {
            fprintf(stderr, "Writing coverage details to %s\n", filename);
        }
        
        // Open coverage ratios file
        snprintf(filename, prefix_len + max_ext_len + 1, "%s.cov_ratios", output_prefix);
        cov_ratios_fp = fopen(filename, "w");
        if (cov_ratios_fp == NULL) {
            fprintf(stderr, "Error: Could not open file %s for writing\n", filename);
        } else {
            fprintf(stderr, "Writing coverage ratios to %s\n", filename);
        }
        
        // Open ratio ranges file
        snprintf(filename, prefix_len + max_ext_len + 1, "%s.ratio_ranges", output_prefix);
        ratio_ranges_fp = fopen(filename, "w");
        if (ratio_ranges_fp == NULL) {
            fprintf(stderr, "Error: Could not open file %s for writing\n", filename);
        } else {
            fprintf(stderr, "Writing ratio ranges to %s\n", filename);
        }
        
        // Open SmKdKn values file
        snprintf(filename, prefix_len + max_ext_len + 1, "%s.SmKdKn", output_prefix);
        smkdkn_fp = fopen(filename, "w");
        if (smkdkn_fp == NULL) {
            fprintf(stderr, "Error: Could not open file %s for writing\n", filename);
        } else {
            fprintf(stderr, "Writing SmKdKn values to %s\n", filename);
        }
        
        free(filename);
    }

    ratio_range_t *ratio_range = (output_prefix != NULL) ? init_ratio_range() : NULL;

    fprintf(stderr, "Estimating Sm Kn Kd values ...\n");

    // One pass over the strand file collects everything the grid needs.
    eval_cache_t cache;
    char cache_err[COUNT_ERROR_SIZE];
    int cache_status = build_eval_cache(&cache, reference_file, k, h, skip_ratios, primer_len,
                                        cov_details_fp, cov_ratios_fp, ratio_range, ref, cache_err, sizeof(cache_err));
    if (cache_status != 0) {
        if (cache_status == -1) fprintf(stderr, "Error: could not open strand file %s\n", reference_file);
        else fprintf(stderr, "Error: %s\n", cache_err);
        if (ratio_range) free_ratio_range(ratio_range);
        if (cov_details_fp) fclose(cov_details_fp);
        if (cov_ratios_fp) fclose(cov_ratios_fp);
        if (ratio_ranges_fp) fclose(ratio_ranges_fp);
        if (smkdkn_fp) fclose(smkdkn_fp);
        c4x_destroy(h);
        bfc_bf_destroy(reference.bloom);
        return 1;
    }
    if (cache.strand_num == 0) {
        fprintf(stderr, "Error: strand file %s contained no sequences\n", reference_file);
        free_eval_cache(&cache);
        return 1;
    }

    // suffix[c] = number of k-mers with coverage >= c (target and sequencing).
    long long *tg_suffix, *seq_suffix;
    CALLOC(tg_suffix, KC_MAX + 2);
    CALLOC(seq_suffix, KC_MAX + 2);
    for (int c = KC_MAX; c >= 0; --c) {
        tg_suffix[c] = tg_suffix[c + 1] + cache.target_hist[c];
        seq_suffix[c] = seq_suffix[c + 1] + cache.seq_hist[c];
    }

    // If max_R is not specified or less than max_cov_ratio, only use max_cov_ratio
    if (max_R <= 0 || max_R < max_cov_ratio) {
        max_R = max_cov_ratio;
    }

    fprintf(out, "Ratio\tCoverage\tTotal\tPaths\tNoise\tExist\tLost\tSm\tKd\tKn\n");
    if (smkdkn_fp != NULL) {
        fprintf(smkdkn_fp, "Ratio\tCoverage\tTotal\tPaths\tNoise\tExist\tLost\tSm\tKd\tKn\n");
    }

    // Evaluate the ratio x coverage grid from precomputed aggregates instead of
    // rescanning every strand per cell. A strand is "recovered" in cell
    // (ratio, cov) iff it has k-mers, its min coverage > cov, and either
    // ratio <= 1.0 or its max adjacent ratio <= ratio. That predicate factors
    // into two regimes evaluated in O(1)/O(#covs) per ratio:
    //   ratio <= 1.0 : count = #{valid strands with min_cov > cov}, from the
    //                  min-coverage suffix histogram mc_suffix (ratio-independent).
    //   ratio  > 1.0 : count = #{valid strands with min_cov > cov AND
    //                  max_ratio <= ratio}; strands are folded in by ascending
    //                  max_ratio as ratio grows, maintained as a per-cov
    //                  difference array. Comparisons use the same doubles and the
    //                  same accumulated ratio sequence as the old triple loop, so
    //                  the emitted table is byte-for-byte identical.
    int n_covs = max_cov_cut - min_cov_cut + 1;

    long long *mc_suffix; // mc_suffix[c] = #{valid strands with min_cov >= c}
    CALLOC(mc_suffix, KC_MAX + 2);
    strand_rc_t *rc; // valid strands, later sorted by ascending max_ratio
    MALLOC(rc, cache.strand_num ? cache.strand_num : 1);
    int nrc = 0;
    for (int snum = 0; snum < cache.strand_num; snum++) {
        int mc = cache.min_cov[snum];
        if (mc == INT_MIN) continue; // strand had no k-mers
        if (mc > KC_MAX) mc = KC_MAX;
        mc_suffix[mc]++;
        rc[nrc].max_ratio = cache.max_ratio[snum];
        rc[nrc].min_cov = cache.min_cov[snum];
        nrc++;
    }
    for (int c = KC_MAX; c >= 0; --c) mc_suffix[c] += mc_suffix[c + 1];
    qsort(rc, nrc, sizeof(*rc), cmp_strand_rc);

    long long *cov_diff; // difference array over cov index for the ratio>1 regime
    CALLOC(cov_diff, n_covs + 1);
    int rc_ptr = 0; // strands with max_ratio <= current ratio already folded in

    for (double ratio = max_cov_ratio; ratio <= max_R + 0.001; ratio += step_size) {
        // Fold in every strand whose max adjacent ratio is now within the cap.
        while (rc_ptr < nrc && rc[rc_ptr].max_ratio <= ratio) {
            int mc = rc[rc_ptr].min_cov;
            int hi = mc - 1 < max_cov_cut ? mc - 1 : max_cov_cut; // last cov with min_cov > cov
            if (hi >= min_cov_cut) {
                int ci1 = hi - min_cov_cut; // inclusive cov index
                cov_diff[0] += 1;
                cov_diff[ci1 + 1] -= 1;
            }
            rc_ptr++;
        }

        long long run = 0; // running prefix of cov_diff for the ratio>1 regime
        for (int cov = min_cov_cut; cov <= max_cov_cut; cov++) {
            int ci = cov - min_cov_cut;
            long long recovered;
            if (ratio <= 1.0) {
                long idx = (long)cov + 1;
                if (idx > KC_MAX + 1) idx = KC_MAX + 1;
                recovered = mc_suffix[idx];
            } else {
                run += cov_diff[ci];
                recovered = run;
            }
            int exist_strand_num = (int)recovered;

            long long exist_km = suffix_at(tg_suffix, (long)cov + 1);
            long long lose_km = cache.target_total - exist_km;
            long long noise_km = ref ? -1 : suffix_at(seq_suffix, (long)cov + 1) - exist_km;

            double sm = (double)exist_strand_num / cache.strand_num;
            double kd = (double)lose_km / (lose_km + exist_km);

            write_smkdkn_row(out, ratio, cov, cache.strand_num, exist_strand_num,
                              noise_km, exist_km, lose_km, sm, kd);
            if (smkdkn_fp != NULL) {
                write_smkdkn_row(smkdkn_fp, ratio, cov, cache.strand_num, exist_strand_num,
                                  noise_km, exist_km, lose_km, sm, kd);
            }
        }
    }

    free(cov_diff);
    free(rc);
    free(mc_suffix);
    free(tg_suffix);
    free(seq_suffix);

    // Write ratio ranges to file
    if (ratio_range && ratio_ranges_fp) {
        write_ratio_range(ratio_ranges_fp, ratio_range);
    }
    if (ratio_range) free_ratio_range(ratio_range);
    free_eval_cache(&cache);

    // Close files if they were opened
    if (cov_details_fp != NULL) {
        fclose(cov_details_fp);
    }
    if (cov_ratios_fp != NULL) {
        fclose(cov_ratios_fp);
    }
    if (ratio_ranges_fp != NULL) {
        fclose(ratio_ranges_fp);
    }
    if (smkdkn_fp != NULL) {
        fclose(smkdkn_fp);
    }

    for(i = 0; i < 1<<p; ++i) {
        kc_c4_destroy(h->h[i]);
    }

    free(h->h); free(h);
    bfc_bf_destroy(reference.bloom);
    return 0;
}

int dstoreqc_analyze_command(int argc, char *argv[])
{
    return analyzer_command(argc, argv, 0);
}

int dstoreqc_kernel_command(int argc, char *argv[])
{
    return analyzer_command(argc, argv, 1);
}

static void dq_usage(FILE *out)
{
    fprintf(out, "Usage: dstoreqc decodability [options] <reference.fa> <reads.fa/fq[.gz]> ...\n");
    fprintf(out, "Predict, from k-mer coverage alone, which strands a DBGPS-style decoder returns.\n");
    fprintf(out, "Options:\n");
    fprintf(out, "  -h, --help            show this help\n");
    fprintf(out, "  -k INT                k-mer size [31]\n");
    fprintf(out, "  -t INT                number of threads [3]\n");
    fprintf(out, "  -L INT                maximal read length for k-mer counting [200]\n");
    fprintf(out, "  -c INT                decoder coverage cutoff [1]\n");
    fprintf(out, "  -r FLOAT              decoder adjacent coverage ratio [2.55]\n");
    fprintf(out, "  --primer INT          5' primer length [18]\n");
    fprintf(out, "  --index-length INT    index length [16]\n");
    fprintf(out, "  --path-length INT     payload + CRC length walked after the index [148]\n");
    fprintf(out, "  --waive-kmers LIST    comma-separated strand k-mer indices entered without the ratio test\n");
    fprintf(out, "  --no-extra-step       model a walk that stops at the path end\n");
    fprintf(out, "  --config SPEC         add a configuration, cutoff:ratio[:kmer+kmer|-[:extra|noextra]];\n");
    fprintf(out, "                        repeatable, and replaces -c/-r as the primary when given\n");
    fprintf(out, "  --per-strand FILE     write one row per strand, with a column per configuration\n");
    fprintf(out, "  --json                write JSON instead of a table\n\n");
}

static int dq_parse_option_int(const char *text, const char *name, int *value)
{
    char *end;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (errno || end == text || *end || parsed < 0 || parsed > INT_MAX) {
        fprintf(stderr, "Error: %s must be a non-negative integer\n", name);
        return -1;
    }
    *value = (int)parsed;
    return 0;
}

static int dq_write_per_strand(const char *path, const dq_table_t *t, const dq_result_t *results, int n_results)
{
    FILE *fp = fopen(path, "w");
    if (fp == NULL) {
        fprintf(stderr, "Error: could not open %s for writing\n", path);
        return -1;
    }
    fprintf(fp, "strand\tfailure\tposition");
    for (int c = 0; c < n_results; ++c) fprintf(fp, "\tconfig%d_decodable", c);
    fputc('\n', fp);
    for (int i = 0; i < t->n; ++i) {
        dq_verdict_t v = dq_table_verdict(t, i, &results[0].config);
        fprintf(fp, "%s\t%s\t%d", t->names[i], dq_failure_names[v.kind], v.position);
        for (int c = 0; c < n_results; ++c)
            fprintf(fp, "\t%d", dq_table_verdict(t, i, &results[c].config).kind == DQ_OK);
        fputc('\n', fp);
    }
    fclose(fp);
    return 0;
}

int dstoreqc_decodability_command(int argc, char *argv[])
{
    enum { OPT_PRIMER = 310, OPT_INDEX, OPT_PATH, OPT_WAIVE, OPT_NO_EXTRA, OPT_CONFIG, OPT_PER_STRAND, OPT_JSON };
    static const ko_longopt_t long_options[] = {
        {"help", 0, 'h'},
        {"primer", 1, OPT_PRIMER}, {"index-length", 1, OPT_INDEX}, {"path-length", 1, OPT_PATH},
        {"waive-kmers", 1, OPT_WAIVE}, {"no-extra-step", 0, OPT_NO_EXTRA},
        {"config", 1, OPT_CONFIG}, {"per-strand", 1, OPT_PER_STRAND}, {"json", 0, OPT_JSON},
        {0, 0, 0}
    };
    int c, k = 31, n_thread = 3, read_len = 200, help = 0, json = 0;
    int primer_front = 18, index_len = 16, path_len = 148;
    const char *per_strand = NULL;
    dq_config_t primary = {1, 2.55, 1, 0, {0}};
    char err[256];
    enum { MAX_CONFIGS = 512 };
    const char **specs;
    int n_specs = 0;
    MALLOC(specs, MAX_CONFIGS);

    ketopt_t o = KETOPT_INIT;
    while ((c = ketopt(&o, argc, argv, 1, "hk:t:L:c:r:", long_options)) >= 0) {
        int failed = 0;
        if (c == '?' || c == ':') {
            fprintf(stderr, "Error: unknown option or missing option argument\n");
            failed = 1;
        } else if (c == 'h') help = 1;
        else if (c == 'k') failed = dq_parse_option_int(o.arg, "-k", &k);
        else if (c == 't') failed = dq_parse_option_int(o.arg, "-t", &n_thread);
        else if (c == 'L') failed = dq_parse_option_int(o.arg, "-L", &read_len);
        else if (c == 'c') failed = dq_parse_option_int(o.arg, "-c", &primary.cutoff);
        else if (c == 'r') {
            char *end;
            primary.ratio = strtod(o.arg, &end);
            if (end == o.arg || *end || !(primary.ratio >= 1.0)) {
                fprintf(stderr, "Error: -r must be at least 1\n");
                failed = 1;
            }
        }
        else if (c == OPT_PRIMER) failed = dq_parse_option_int(o.arg, "--primer", &primer_front);
        else if (c == OPT_INDEX) failed = dq_parse_option_int(o.arg, "--index-length", &index_len);
        else if (c == OPT_PATH) failed = dq_parse_option_int(o.arg, "--path-length", &path_len);
        else if (c == OPT_NO_EXTRA) primary.extra_step = 0;
        else if (c == OPT_JSON) json = 1;
        else if (c == OPT_PER_STRAND) per_strand = o.arg;
        else if (c == OPT_CONFIG) {
            if (n_specs == MAX_CONFIGS) {
                fprintf(stderr, "Error: at most %d --config options\n", MAX_CONFIGS);
                failed = 1;
            } else specs[n_specs++] = o.arg;
        } else if (c == OPT_WAIVE) {
            const char *p = o.arg;
            primary.n_waive = 0;
            for (;;) {
                char *end;
                long kmer = strtol(p, &end, 10);
                if (end == p || kmer < 0 || primary.n_waive == DQ_MAX_WAIVE) {
                    fprintf(stderr, "Error: --waive-kmers takes up to %d comma-separated k-mer indices\n", DQ_MAX_WAIVE);
                    failed = 1;
                    break;
                }
                primary.waive[primary.n_waive++] = (int)kmer;
                if (*end != ',') {
                    failed = *end != '\0';
                    if (failed) fprintf(stderr, "Error: --waive-kmers takes comma-separated k-mer indices\n");
                    break;
                }
                p = end + 1;
            }
        }
        if (failed) {
            free(specs);
            return 1;
        }
    }
    if (help || argc - o.ind < 2) {
        dq_usage(help ? stdout : stderr);
        free(specs);
        return help ? 0 : 1;
    }
    if (k < 1 || k > 31 || n_thread < 1 || primary.cutoff >= KC_MAX ||
        dq_check_layout(k, primer_front, index_len, path_len, err, sizeof(err)) != 0) {
        fprintf(stderr, "Error: %s\n", k < 1 || k > 31 ? "-k must be between 1 and 31"
                : n_thread < 1 ? "-t must be at least 1"
                : primary.cutoff >= KC_MAX ? "-c is beyond the saturating count" : err);
        free(specs);
        return 1;
    }

    int n_results = n_specs ? n_specs : 1;
    dq_result_t *results;
    CALLOC(results, n_results);
    results[0].config = primary;
    for (int s = 0; s < n_specs; ++s)
        if (dq_parse_config(specs[s], &results[s].config, &primary, err, sizeof(err)) != 0) {
            fprintf(stderr, "Error: %s\n", err);
            free(results);
            free(specs);
            return 1;
        }
    free(specs);

    const char *reference_file = argv[o.ind];
    kc_c4x_t *h = NULL;
    char count_err[COUNT_ERROR_SIZE];
    if (count_files_into(argv + o.ind + 1, argc - o.ind - 1, &h, k, KC_BITS, 10000000, n_thread, read_len, NULL,
                         count_err, sizeof(count_err)) != COUNT_OK) {
        fprintf(stderr, "Error: %s\n", count_err);
        c4x_destroy(h);
        free(results);
        return 1;
    }

    dq_table_t table;
    int loaded = dq_table_load(&table, h, k, reference_file, primer_front, index_len, path_len, n_thread,
                               count_err, sizeof(count_err));
    if (loaded != 0) {
        if (loaded == -1) fprintf(stderr, "Error: could not open strand file %s\n", reference_file);
        else fprintf(stderr, "Error: %s\n", count_err);
        c4x_destroy(h);
        free(results);
        return 1;
    }
    int status = 0;
    if (table.n == 0) {
        fprintf(stderr, "Error: strand file %s contained no sequences\n", reference_file);
        status = 1;
    } else {
        for (int r = 0; r < n_results; ++r) dq_tally(&table, &results[r]);
        if (per_strand && dq_write_per_strand(per_strand, &table, results, n_results) != 0) status = 1;
    }
    if (status == 0 && json) {
        dq_write_json(stdout, &table, results, n_results, reference_file, primer_front, index_len, path_len, 0);
        fprintf(stdout, "}\n");
    } else if (status == 0) {
        printf("Cutoff\tRatio\tWaived\tExtraStep\tTotal\tDecodable\tFraction");
        for (int kind = 1; kind < DQ_FAILURE_KINDS; ++kind) printf("\t%s", dq_failure_names[kind]);
        putchar('\n');
        for (int r = 0; r < n_results; ++r) {
            const dq_result_t *result = &results[r];
            printf("%d\t%g\t", result->config.cutoff, result->config.ratio);
            for (int w = 0; w < result->config.n_waive; ++w) printf("%s%d", w ? "," : "", result->config.waive[w]);
            printf("%s\t%s\t%d\t%lld\t%f", result->config.n_waive ? "" : "-", result->config.extra_step ? "yes" : "no",
                   table.n, result->decodable, (double)result->decodable / table.n);
            for (int kind = 1; kind < DQ_FAILURE_KINDS; ++kind) printf("\t%lld", result->failures[kind]);
            putchar('\n');
        }
    }
    dq_table_free(&table);
    c4x_destroy(h);
    free(results);
    return status;
}

int dstoreqc_analyze_reference(const dstoreqc_analysis_options_t *input, FILE *out)
{
    analyzer_options_t options = {0};
    options.input = *input;
    options.ratio_step = 0.20;
    options.bloom_bits = 16;
    return analyzer_execute(&options, 0, out);
}
