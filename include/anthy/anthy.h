/* anthy/anthy.h - Anthy-compatible subset provided by libmzcjr.
 *
 * This is NOT libanthy. It provides only the API surface MoFEP uses,
 * backed by the Mzcjr kana-kanji conversion core. Strings are
 * Shift_JIS (the core is Shift_JIS native, so unlike libsj3anthy
 * no EUC-JP conversion happens here). A single context is
 * supported; anthy_create_context() always returns the same
 * context. Dictionary setup is done through mzcjr_init() (see
 * mzcjr.h); anthy_init() only reports whether that has happened,
 * and anthy_quit() is equivalent to mzcjr_quit().
 *
 * Candidates of a segment are enumerated as: the chosen candidate,
 * then same-span dictionary candidates in word-cost order
 * (duplicate surfaces removed; user-dictionary words included).
 * nr_candidate counts these dictionary candidates only, as in
 * libanthy / libsj3anthy; the special candidates unconverted /
 * hiragana / katakana / halfwidth katakana are addressed
 * exclusively by the negative NTH_* indices.
 *
 * anthy_commit_segment() learns the committed dictionary
 * candidate (reading+surface bonus, written back immediately).
 * Committing a special candidate (NTH_* index) learns nothing,
 * matching the core rule that kana-only confirmations are not
 * learned.
 */
#ifndef ANTHY_ANTHY_H
#define ANTHY_ANTHY_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct anthy_context *anthy_context_t;

struct anthy_conv_stat {
	int nr_segment;
};

struct anthy_segment_stat {
	int nr_candidate;
	int seg_len;		/* segment reading length, in kana */
};

/* Encoding values kept source-compatible with libanthy /
 * libsj3anthy. libmzcjr only speaks Shift_JIS:
 * anthy_context_set_encoding() records the value but performs
 * no conversion, whatever is passed (libsj3anthy likewise only
 * stored it). Callers must pass Shift_JIS strings. */
#define ANTHY_EUC_JP_ENCODING 1	/* not supported: ignored */
#define ANTHY_UTF8_ENCODING   2	/* not supported: ignored */
#define ANTHY_SJIS_ENCODING   3	/* libmzcjr extension */

#define NTH_UNCONVERTED_CANDIDATE (-1)
#define NTH_HIRAGANA_CANDIDATE    (-2)
#define NTH_KATAKANA_CANDIDATE    (-3)
#define NTH_HALFKANA_CANDIDATE    (-4)

int anthy_init(void);		/* 0 if mzcjr_init() has succeeded */
void anthy_quit(void);		/* equivalent to mzcjr_quit() */
anthy_context_t anthy_create_context(void);
void anthy_release_context(anthy_context_t ac);
void anthy_context_set_encoding(anthy_context_t ac, int encoding);
int anthy_set_string(anthy_context_t ac, const char *str);
int anthy_get_stat(anthy_context_t ac, struct anthy_conv_stat *st);
int anthy_get_segment_stat(anthy_context_t ac, int seg,
			   struct anthy_segment_stat *ss);
int anthy_get_segment(anthy_context_t ac, int seg, int cand,
		      char *buf, int buf_size);
int anthy_resize_segment(anthy_context_t ac, int seg, int delta);
int anthy_commit_segment(anthy_context_t ac, int seg, int cand);

#ifdef __cplusplus
}
#endif

#endif /* ANTHY_ANTHY_H */
