/* mzcjr.h - Mzcjr: Mozc-style kana-kanji conversion library for
 * Human68k / X68000 (MoFEP/M engine).
 *
 * The conversion core is derived from the m68k-kkc prototype:
 * unigram word costs + POS bigram connection costs over a lattice,
 * beam search, bucketed on-disk dictionary (M68D format v1-v4).
 * All strings are Shift_JIS. The caller owns all memory (a single
 * work buffer, see mzcjr_work_size()) and all file I/O conventions
 * (callbacks below, e.g. Human68k DOS calls from a resident FEP
 * driver). The library itself has no stdio dependency and keeps
 * only a pointer to the caller's work buffer as static state.
 *
 * File-open timing (Human68k drive names may change between
 * driver installation and actual use):
 *  - main dictionary (MZCJR.DIC): opened by mzcjr_init() at
 *    installation time and kept open; header, connection matrix
 *    and bucket index stay resident, buckets are read on demand.
 *  - user dictionary (MUSERDIC.TXT): path only at init; loaded
 *    lazily at first conversion (or first add/delete) into a
 *    fixed in-memory table, then closed. A missing file is
 *    created empty. Add/delete rewrite the whole file
 *    (open/close each time).
 *  - learning file (MLEARN.DAT): path only at init; loaded lazily
 *    at first use (first conversion / learning), then closed.
 *    Write-back opens/closes each time and is skipped when
 *    nothing changed. A missing file is normal: it is created
 *    on the first write-back. Word lines are
 *    "reading<TAB>surface<TAB>bonus"; segment-boundary lines
 *    append a fourth field (next segment head), which older
 *    versions harmlessly read as a word line.
 */
#ifndef MZCJR_H
#define MZCJR_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MZCJR_VERSION "0.1.0"

typedef struct {
	const char *dict_path;	/* main dictionary (MZCJR.DIC) */
	const char *user_dict_path; /* optional, may be NULL */
	const char *study_path;	/* optional learning file, may be NULL */
	void *work_buf;		/* caller-supplied work area;
				   see mzcjr_work_size(). Must be
				   even-aligned. */
	long work_size;
	/* File I/O callbacks (same signatures as libsj3anthy).
	 * open/open_rw return a handle >= 0 or a negative error;
	 * open_rw with create != 0 creates or truncates the file.
	 * seek returns the new position or a negative error
	 * (mode: 0 = from head, 1 = current, 2 = from end).
	 * read/write return bytes transferred or a negative error;
	 * short transfers are retried by the library.
	 * open_rw/write may be NULL only when neither the user
	 * dictionary nor the learning file is used. */
	int (*open)(const char *path);
	int (*open_rw)(const char *path, int create);
	long (*seek)(int handle, long offset, int mode);
	long (*read)(int handle, void *buf, long len);
	long (*write)(int handle, const void *buf, long len);
	int (*close)(int handle);
} mzcjr_config;

/* Lazy-open state of the user dictionary / learning file. */
enum {
	MZCJR_LAZY_NONE = 0,	/* path not given */
	MZCJR_LAZY_PENDING,	/* path remembered, not opened yet */
	MZCJR_LAZY_LOADED,	/* opened and loaded */
	MZCJR_LAZY_OPEN_FAILED	/* open failed (e.g. file missing);
				   conversion continues without it.
				   For the learning file the file is
				   created on the next write-back. */
};

typedef struct {
	int initialized;
	int dict_version;	/* M68D format version */
	int pos_count;
	int bucket_count;
	long dict_file_size;
	long max_bucket_size;
	long work_size;		/* bytes of work area in use */
	long last_read_bytes;	/* dictionary bytes read by the
				   most recent conversion */
	long last_seeks;	/* seeks by the most recent conversion */
	int user_dict_state;	/* MZCJR_LAZY_* */
	int user_dict_entries;	/* user words currently held */
	int user_dict_truncated; /* table/pool full: rest of the
				   file was not loaded */
	int user_dict_dirty;	/* user dictionary not yet written */
	int study_state;	/* MZCJR_LAZY_* */
	int study_entries;	/* learning entries currently held */
	int boundary_entries;	/* segment-boundary entries held */
	int study_dirty;	/* learning data not yet written back */
	int suppress_lazy;	/* lazy opening currently suppressed */
} mzcjr_stats_t;

/* Bytes of work area the caller must supply. */
long mzcjr_work_size(void);

/* Library version string (MZCJR_VERSION). */
const char *mzcjr_version(void);

/* Open the main dictionary and prepare conversion. The user
 * dictionary and learning file paths are only remembered here;
 * they are opened lazily at first use. Returns 0 on success,
 * negative on failure (bad config -10, work buffer too small
 * -11, already initialized -12, dictionary open/format errors
 * -1..-9). On failure nothing stays resident and the caller can
 * fall back to romaji-only operation. */
int mzcjr_init(const mzcjr_config *cfg);

/* Write back pending learning data (unless suppressed), close
 * the main dictionary and release the work buffer. */
void mzcjr_quit(void);

/* Write back pending learning / user-dictionary data now.
 * Does nothing (and does not create files) when nothing
 * changed. Returns 0 on success, -1 on I/O failure, -2 while
 * lazy opening is suppressed (data stays dirty for a later
 * flush). Call at FEP OFF or shutdown to be safe. */
int mzcjr_flush(void);

/* Suppress lazy opening of the user dictionary and learning
 * file while on != 0. For the install-time test conversion,
 * which must not open files named by post-rename paths. */
void mzcjr_suppress_lazy(int on);

/* Diagnostics for banner / verbose display. */
void mzcjr_stats(mzcjr_stats_t *out);

/* ---- Conversion (Shift_JIS) ---- */

/* Convert a reading. Returns the total score (>= 0, clamped;
 * user words can make the raw score negative) or a negative
 * error. Segment/candidate information of the most
 * recent conversion stays available until the next call. */
int mzcjr_convert(const char *yomi_sjis, char *out_buf,
		  size_t out_buf_size);

int mzcjr_segment_count(void);
/* Reading byte range [start, end) of a segment; -1 if invalid. */
int mzcjr_segment_range(int seg_idx, int *start_pos, int *end_pos);
/* Candidates of a segment: chosen candidate first, then
 * same-span dictionary candidates by word cost (duplicate
 * surfaces removed), then hiragana / katakana specials. */
int mzcjr_candidate_count(int seg_idx);
/* nth candidate surface; returns its byte length or -1. */
int mzcjr_get_candidate(int seg_idx, int nth, char *out_buf,
			size_t out_buf_size);
/* Expand/shrink a segment by delta_chars characters and
 * re-convert the rest. Returns the new segment count or -1
 * (segments unchanged). */
int mzcjr_resize_segment(int seg_idx, int delta_chars);

/* Learn the nth candidate of a segment as the chosen surface
 * for its reading (kana-only confirmations are not learned,
 * except single-kana particles, which learn at a small bonus;
 * committing a different surface for a single-kana reading
 * decays competing learning entries).
 * Also writes the learning file back unless suppressed. */
int mzcjr_learn_commit(int seg_idx, int nth);
/* Learn an explicit reading+surface pair. */
int mzcjr_learn_add(const char *yomi_sjis, const char *surf_sjis);
/* Commit a segment with an explicit surface (e.g. a special
 * candidate from the Anthy wrapper). Word learning is skipped
 * for kana-only surfaces (except single-kana particles), but
 * a resized segment still records its boundary (see below). */
int mzcjr_learn_commit_surface(int seg_idx, const char *surf_sjis);
/* Learn a segment boundary explicitly: the segment reading
 * yomi_sjis followed by next_head_sjis (first two kana of the
 * next segment, may be NULL/empty for a sentence-final segment)
 * is preferred as one segment with surface surf_sjis. Bonus
 * starts at 4000, +1000 per re-learning, capped at 8000;
 * conflicting boundaries (a longer/shorter span over the same
 * reading) decay. Normally recorded automatically by
 * mzcjr_learn_commit() for segments resized with
 * mzcjr_resize_segment(); unresized segments are not learned. */
int mzcjr_learn_boundary(const char *yomi_sjis,
			 const char *next_head_sjis,
			 const char *surf_sjis);

/* ---- User dictionary (MUSERDIC.TXT, Shift_JIS) ----
 * Text format, one word per line:
 *   reading<TAB>surface<TAB>pos-label
 * The pos label is one of the six Japanese labels for noun /
 * proper noun / verb / adjective / adverb / other (see
 * README); it may be omitted (noun), and an unknown label is
 * also treated as noun instead of invalidating the line.
 * Blank lines and lines starting with '#' are skipped on load
 * (comments are not preserved on rewrite). Words match the
 * reading exactly (no verb conjugation) and are injected into
 * the lattice at low cost, so they normally become the first
 * candidate and always appear in the candidate list. */

/* Register a word (or update the label of an existing
 * reading+surface pair) and rewrite the file. pos_label may
 * be NULL (noun). Works before the lazy load has happened
 * (loads first). Returns 0 on success, -1 if no user
 * dictionary path / invalid word / I/O failure, -2 while lazy
 * opening is suppressed, -3 when the table is full. */
int mzcjr_add_word(const char *yomi_sjis, const char *surf_sjis,
		   const char *pos_label_sjis);
/* Delete a word and rewrite the file. pos_label may be NULL
 * to match any label. Returns 0 on success, -1 if no user
 * dictionary path / I/O failure, -2 while suppressed,
 * -4 when the word is not registered. */
int mzcjr_delete_word(const char *yomi_sjis, const char *surf_sjis,
		      const char *pos_label_sjis);

#ifdef __cplusplus
}
#endif

#endif /* MZCJR_H */
