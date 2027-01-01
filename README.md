# mzcjr-x68k

Mzcjr — Mozc-style kana-kanji conversion engine for Human68k / X68000,
built as the MoFEP/M engine library `libmzcjr`.

The conversion model follows Mozc's skeleton (unigram word costs +
POS bigram connection costs over a lattice, Viterbi/beam search) but
is reimplemented for a resident FEP on MC68000: the dictionary
(M68D format) stays on disk in reading-keyed buckets and is read on
demand through caller I/O callbacks; only the header, the
int8-quantized connection matrix, the bucket index and a bucket
cache stay in RAM. All strings are Shift_JIS. The code is an
original reimplementation of the Mozc-style model for MC68000;
it does not contain Mozc source code. Only the dictionary data
is derived from the Mozc OSS dictionary (see License below).

## Status

Stage 1 (library separation), stage 2 (user dictionary) and
stage 3 (Anthy-compatible wrapper) done:

- `include/mzcjr.h` — public API: `mzcjr_init` / `mzcjr_quit` /
  `mzcjr_flush` / `mzcjr_suppress_lazy` / `mzcjr_stats`, conversion,
  segment/candidate access, segment resize, learning commit.
  Caller supplies the work buffer (`mzcjr_work_size()`, about
  151KB in the default configuration) and file I/O callbacks
  (same signatures as libsj3anthy). The core has no stdio
  dependency and no static state besides a pointer to the
  caller's work buffer.
- Main dictionary `MZCJR.DIC` is opened at init and kept open.
  Learning file `MLEARN.DAT` is remembered by path only, loaded
  lazily at first use, written back on each commit / flush
  (skipped when unchanged, created when missing).
  `mzcjr_suppress_lazy()` blocks lazy opening for install-time
  test conversion; lazy-open failure is retained in
  `mzcjr_stats()` instead of failing silently.
- User dictionary `MUSERDIC.TXT` is a Shift_JIS text file, one
  word per line: `reading<TAB>surface<TAB>pos-label`. The label
  is one of the six Japanese labels (noun / proper noun / verb /
  adjective / adverb / other), may be omitted (noun), and an
  unknown label is treated as noun. It is loaded lazily at first
  conversion into a fixed table (512 words, 8KB string pool;
  overflow truncates the load and is reported in
  `mzcjr_stats()`), created empty when missing, and rewritten
  whole on `mzcjr_add_word()` / `mzcjr_delete_word()`. Words
  match the reading exactly (no conjugation) and are injected
  at low cost. Blank lines and `#` comments are skipped on
  load but not preserved on rewrite.
- `include/anthy/anthy.h` + `src/mzcjr_anthy.c` — the
  Anthy-compatible subset MoFEP uses (single context, Shift_JIS
  strings; `anthy_context_set_encoding()` only records the
  value). Candidates are the chosen candidate, same-span
  dictionary candidates in cost order (duplicates removed, user
  words included), then the special candidates unconverted /
  hiragana / katakana / halfwidth katakana, deduplicated; the
  negative `NTH_*` indices also address the specials directly.
  Committing a dictionary candidate learns it; committing a
  special candidate learns no word, except a single-kana
  particle (see below). For a single-kana segment the
  dictionary candidate whose surface equals the reading
  (e.g. は) stays in the candidate list, so it can be picked
  and learned there; `nr_candidate` then includes that one
  hiragana entry, unlike the other MoFEP engines.
- Single-kana particle learning is capped low (non-kana
  surface 1000, kana surface 2000 starting at 500/+500;
  existing entries are clamped on load), so a mis-learned
  は→葉 cannot lock in. Committing a different surface for
  a single-kana reading decays competing entries by 4000
  (commit-time only; the 128-entry table scan is the whole
  cost).
- Long input: the lattice holds 1024 nodes (was 512, which
  exhausted around 20 kana and left the tail as single-kana
  fallback segments that could not be resized). Inputs over
  72 bytes are built in two passes (first pass caps each span
  at 6 candidates so every position is covered, second pass
  fills the rest); shorter inputs use the single pass as
  before and are rebuilt two-pass only if they overflow.
  32 nodes are reserved during construction so resize always
  has room. The surface pool is 4096 bytes (measured use
  ~2.5KB max), offsetting most of the node increase.
- Speed: fetching candidate 0 returns the chosen node's
  surface directly without building the candidate list/map
  (built only for a candidate count or a non-first
  candidate), and the beam width is 10 (was 12; a 344-sentence
  set showed no previously-correct sentence breaking).
  Together about 15% faster on the display path, work buffer
  2,064 bytes smaller, dictionary unchanged.
- Speed (hotspot pass): `learn_bonus` is pre-filtered by a
  32-byte mixed-index bitmap and the learning hash is
  multiply-free (`h = h*33 + c`; MC68000 has no 32-bit
  multiply, so FNV-1a cost a `__mulsi3` call per byte).
  Chunk scans skip records before the target group with
  big-endian integer compares instead of `memcmp`, and the
  mismatch test is inlined into the scan loop with match
  handling split out. Output is byte-identical on a
  344-sentence set (empty and loaded learning file);
  about 20-28% faster at 10MHz in XEiJ (dictionary from
  RAM), work buffer +32 bytes, still `-Os`.
- Segment-boundary learning: when a segment resized with
  `anthy_resize_segment()` / `mzcjr_resize_segment()` is
  committed, its boundary (segment reading + first two kana of
  the next segment, with the chosen surface) is recorded
  together with the word learning. On later conversions a
  bonus (4000 initially, +1000 per re-learning, capped at
  8000; 128 entries, LRU) favours taking that span as one
  segment. Learned spans missing from the lattice due to
  candidate pruning are rescanned without pruning, and the
  learned surface is injected directly when no dictionary
  candidate provides it. Resizing back over a learned
  boundary decays/removes the conflicting entry. Boundary
  lines in `MLEARN.DAT` append a fourth field (next segment
  head) to the word-line format, so older versions read them
  as word lines and old files load unchanged.

## Build

Requires elf2x68k (`m68k-xelf-gcc`) on PATH, or set
`ELF2X68K=<dir>` to use `<dir>/bin/`.

```
make            # libmzcjr.a
make test       # host (ASan) + run68 comparison tests
make clean
```

The test converts known sentences with the sample dictionary
(`tests/sample.dic`) and, when a real dictionary is supplied
(`REAL_DIC=<path>`, default: skipped when not present), also
with it, and checks candidate lists, segment
resize, learning save/reload, user-dictionary register/delete/
reload/overflow, lazy opening and suppression, and the
Anthy-compatible wrapper (candidates, specials, commit learning,
resize, segment-boundary learning).
Host and run68 outputs must match exactly.

## Dictionary

The dictionary binary `MZCJR.DIC` is not included in this
repository; it is distributed separately as a release asset
(dictionary + README + license), like the sj3 dictionary
release. You can also generate it yourself:

1. Obtain the Mozc OSS dictionary data from the Mozc
   repository (https://github.com/google/mozc), directory
   `src/data/dictionary_oss/` (`dictionary00.txt` ...
   `dictionary09.txt`, `connection_single_column.txt`,
   `id.def`). That data is not redistributed here.
2. Run the compiler with its defaults:

```
python3 tools/build_dic.py \
  --dict mozc/src/data/dictionary_oss/dictionary0*.txt \
  --conn mozc/src/data/dictionary_oss/connection_single_column.txt \
  --id-def mozc/src/data/dictionary_oss/id.def \
  --out MZCJR.DIC
```

`tools/build_dic.py` compiles Mozc OSS dictionary data into the
M68D binary dictionary. Defaults: `--max-cost 6000`,
`--katakana-penalty 800`, `--pos-count 160` (157 POS clusters),
soft-min connection aggregation (tau=1000), `--word-cost-scale
0.7`, `--hiragana-penalty 500`, connection quantization step 64,
`--kakari-particle-bonus 500` (discount on the 係助詞 cluster's
outgoing connection costs, correcting cluster-aggregation
inflation that flipped は to 葉 in context; 0 disables).
The resulting `MZCJR.DIC` is about 5.5MB / 227k words / 3,978
buckets. See `dic/README.md`.

## License

The library and tools in this repository are distributed under
the MIT License — see `LICENSE`.
Copyright (c) 2026 Yasue.

The dictionary (MZCJR.DIC) is a derivative of the Mozc OSS
dictionary data and is distributed under the same license terms
as the original data — see `licenses/MOZC-LICENSE`.
Redistribution of the dictionary must include that notice.
