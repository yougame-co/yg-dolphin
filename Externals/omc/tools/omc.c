/* omc: look at match records, compare two, compute fingerprints.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/brawl_pplus0.h"
#include "omc/fingerprint.h"
#include "omc/record.h"

static omc_record* load(const char* path) {
  omc_record* r = omc_record_load_file(path);
  if (!r) {
    fprintf(stderr, "%s: not a readable .omr record\n", path);
    exit(2);
  }
  return r;
}

static int info(const char* path) {
  static const char* const keys[] = {"contract", "profile", "mode", "build", "fingerprint"};
  omc_record* r = load(path);
  uint32_t first, n, rows, width, frame;
  uint64_t l1;
  int ports, cols;
  uint16_t bytes;
  size_t k, len;
  const uint8_t* setup = omc_record_setup(r, &len);
  omc_result x;
  for (k = 0; k < sizeof keys / sizeof *keys; k++)
    if (omc_record_get(r, keys[k])) printf("%-12s %s\n", keys[k], omc_record_get(r, keys[k]));
  if (setup) printf("setup        %zu bytes, hash %016llx\n", len, (unsigned long long)omc_bpp0_setup_hash(setup, len));
  if (!omc_record_start_l1(r, &l1)) printf("start L1     %016llx\n", (unsigned long long)l1);
  if (!omc_record_inputs(r, &first, &n, NULL, &ports, &bytes))
    printf("inputs       %u frames from %u, %d ports x %u bytes\n", n, first, ports, bytes);
  n = omc_record_hash_count(r);
  if (n) {
    omc_record_hash_at(r, n - 1, &frame, &l1);
    printf("checkpoints  %u, last at frame %u: %016llx\n", n, frame, (unsigned long long)l1);
  }
  if (!omc_record_proof_info(r, &first, &rows, &cols, &width))
    printf("proof        %u frames from %u, %d columns, %u bytes a row\n", rows, first, cols, width);
  if (!omc_record_result(r, &x)) printf("result       final frame %u\n", x.final_frame);
  omc_record_free(r);
  return 0;
}

static void row_value(const omc_record* r, uint32_t frame, const char* column) {
  omc_proof_column c;
  uint32_t at;
  int i, k;
  const uint8_t* row = omc_record_proof(r, frame);
  for (i = 0; !omc_record_proof_column(r, i, &c, &at); i++)
    if (!strcmp(c.name, column))
      for (k = 0; row && k < c.bytes && k < 32; k++) printf("%02x", row[at + (uint32_t)k]);
}

/* Every column that differs on one frame, in both records. */
static void show_frame(const omc_record* a, const omc_record* b, uint32_t frame) {
  omc_proof_column c, d;
  uint32_t at, bt;
  int i, k;
  const uint8_t *ra = omc_record_proof(a, frame), *rb = omc_record_proof(b, frame);
  for (i = 0; ra && rb && !omc_record_proof_column(a, i, &c, &at); i++)
    for (k = 0; !omc_record_proof_column(b, k, &d, &bt); k++)
      if (c.bytes == d.bytes && !strcmp(c.name, d.name)) {
        if (memcmp(ra + at, rb + bt, c.bytes)) {
          printf("  %-20s ", c.name), row_value(a, frame, c.name);
          printf("  |  "), row_value(b, frame, c.name), printf("\n");
        }
        break;
      }
}

static int diff(const char* pa, const char* pb) {
  omc_record *a = load(pa), *b = load(pb);
  omc_compare c;
  int bad = omc_record_compare(a, b, &c);
  size_t na, nb;
  const uint8_t *sa = omc_record_setup(a, &na), *sb = omc_record_setup(b, &nb);
  if (sa && sb && (na != nb || memcmp(sa, sb, na))) printf("setup records differ\n");
  printf("start L1     %s\n", c.start_l1 < 0 ? "not in both" : c.start_l1 ? "DIFFERENT" : "equal");
  printf("checkpoints  %u compared, ", c.compared_hashes);
  if (c.hash_mismatch) printf("first different at frame %u\n", c.first_bad_hash);
  else printf("no difference\n");
  printf("proof        %u frames compared, ", c.compared_proof_frames);
  if (c.proof_mismatch) {
    printf("first different at frame %u:\n", c.first_bad_proof);
    show_frame(a, b, c.first_bad_proof);
  } else {
    printf("no difference\n");
  }
  printf("%s\n", bad ? "DIFFERENT" : "EQUAL");
  omc_record_free(a), omc_record_free(b);
  return bad;
}

typedef struct {
  int list;
  uint32_t n[4];
} fp_state;

static void seen(void* ctx, const char* path, omc_fp_class c, const uint8_t* sha) {
  fp_state* s = (fp_state*)ctx;
  int i;
  s->n[c]++;
  if (!s->list) return;
  printf("%-9s ", omc_fp_class_name(c));
  for (i = 0; i < 8; i++) sha ? printf("%02x", sha[i]) : printf("--");
  printf(" %s\n", path);
}

static int fingerprint(const char* root, const char* rules_file, int list) {
  fp_state s = {0};
  uint8_t h[32];
  char* text = NULL;
  int i;
#ifdef _WIN32 /* the command line comes in the machine's own encoding */
  wchar_t w[2048];
  char utf8[4096];
  if (MultiByteToWideChar(CP_ACP, 0, root, -1, w, 2048) &&
      WideCharToMultiByte(CP_UTF8, 0, w, -1, utf8, sizeof utf8, NULL, NULL))
    root = utf8;
#endif
  s.list = list;
  if (rules_file) {
    FILE* f = fopen(rules_file, "rb");
    text = (char*)calloc(1, 1 << 20);
    if (!f || !text || fread(text, 1, (1 << 20) - 1, f) == 0) {
      fprintf(stderr, "%s: can't read the rules\n", rules_file);
      return 2;
    }
    fclose(f);
  }
  if (omc_fp_folder(OMC_BPP0_PROFILE, text ? text : omc_bpp0_fp_rules, root, seen, &s, h)) {
    fprintf(stderr, "%s: can't read every file\n", root);
    return 2;
  }
  free(text);
  for (i = 0; i < 4; i++) fprintf(stderr, "%s %u  ", omc_fp_class_name((omc_fp_class)i), s.n[i]);
  fprintf(stderr, "\n");
  for (i = 0; i < 32; i++) printf("%02x", h[i]);
  printf("\n");
  return 0;
}

int kit(int argc, char** argv);
int table(int argc, char** argv);

int main(int argc, char** argv) {
  if (argc >= 4 && !strcmp(argv[1], "kit")) return kit(argc - 2, argv + 2);
  if (argc >= 3 && !strcmp(argv[1], "table")) return table(argc - 2, argv + 2);
  if (argc == 3 && !strcmp(argv[1], "info")) return info(argv[2]);
  if (argc == 4 && !strcmp(argv[1], "diff")) return diff(argv[2], argv[3]);
  if (argc >= 3 && !strcmp(argv[1], "fp")) {
    const char* rules = NULL;
    int list = 0, i;
    for (i = 3; i < argc; i++) {
      if (!strcmp(argv[i], "--list")) list = 1;
      else if (!strcmp(argv[i], "--rules") && i + 1 < argc) rules = argv[++i];
    }
    return fingerprint(argv[2], rules, list);
  }
  fprintf(stderr,
          "omc info <match.omr>\n"
          "omc diff <expected.omr> <got.omr>     first frame and field that differ; exit 0 = equal\n"
          "omc kit <adapter> <match.omr>... [--out folder] [--frames n] [--no-net]   conformance tests\n"
          "omc kit <adapter> --playback <folder> [--build name] [--tag hex|--game folder] [--out folder]   playback.json\n"
          "omc kit --rescore <folder> --out <earlier run's out> [--build name] [--tag hex|--game folder]   playback.json again, no replays\n"
          "omc table <playback.json>... [--json out.json] [--from-index index.tsv]   builds x builds: SAME/DIFFERENT; exit 0 = all SAME\n"
          "omc fp <folder> [--rules file] [--list]   gameplay fingerprint of a game folder\n");
  return 2;
}
