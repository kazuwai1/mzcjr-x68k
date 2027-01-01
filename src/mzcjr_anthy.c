/* mzcjr_anthy.c - Anthy-compatible conversion API over libmzcjr.
 *
 * Thin wrapper on the public mzcjr API: anthy_set_string() runs
 * mzcjr_convert() and keeps a copy of the reading so segment
 * readings (for seg_len and the special candidates) stay
 * available. The core candidate list already ends with hiragana /
 * katakana specials; the wrapper re-orders the tail into the
 * Anthy order (unconverted / hiragana / katakana / halfwidth
 * katakana) and drops duplicates, by filtering core candidates
 * that equal a special surface (except the chosen candidate,
 * which always stays first).  As in libanthy / libsj3anthy and
 * as MoFEP's shared mofep_conv.c expects ("special candidate
 * is not part of the list"), nr_candidate counts dictionary
 * candidates only; the specials are addressed exclusively by
 * the negative NTH_* indices.
 * Exception: for a single-kana segment the dictionary candidate
 * whose surface equals the reading (e.g. は for a particle
 * segment mis-converted to 葉) is kept in the list, so it can
 * be picked -- and learned -- from the candidate list instead
 * of only via forced hiragana.  The katakana duplicate is
 * still dropped.  This makes nr_candidate include that one
 * hiragana entry for single-kana segments, unlike the other
 * MoFEP engines; the shared conversion code only enumerates
 * nr_candidate entries, so the effect is confined to the
 * candidate list contents for such segments.
 * The mapping for the most recent segment is cached (candidate
 * drawing calls get_segment once per candidate; rebuilding the
 * map each time made single-kanji segments extremely slow).
 * The cache is invalidated by set_string / resize / quit.
 * All strings are Shift_JIS.
 */
#include <string.h>

#include "mzcjr.h"
#include "anthy/anthy.h"

#define WRAP_MAX_INPUT 128	/* KKC_MAX_INPUT_BYTES in the core */
#define WRAP_MAX_CAND 64	/* KKC_MAX_CANDIDATES in the core */
#define WRAP_SURF_MAX 256

struct anthy_context { int dummy; };
static struct anthy_context the_context;

static char wrap_reading[WRAP_MAX_INPUT + 1];
static int wrap_valid;		/* a conversion result is held */
static int map_cache_seg = -1;	/* cached candidate-map segment */
static int wrap_encoding = ANTHY_SJIS_ENCODING;

static int initialized(void)
{
	mzcjr_stats_t st;
	mzcjr_stats(&st);
	return st.initialized;
}

int anthy_init(void)
{
	return initialized() ? 0 : -1;
}

void anthy_quit(void)
{
	wrap_valid = 0;
	map_cache_seg = -1;
	mzcjr_quit();
}

anthy_context_t anthy_create_context(void)
{
	return initialized() ? &the_context : NULL;
}

void anthy_release_context(anthy_context_t ac)
{
	(void)ac;	/* single static context, as in libsj3anthy */
}

void anthy_context_set_encoding(anthy_context_t ac, int encoding)
{
	(void)ac;
	/* Recorded only: strings are always Shift_JIS (see header). */
	wrap_encoding = encoding;
}

/* ---- Shift_JIS helpers ---- */

static int sjis_step(const unsigned char *p, int rem)
{
	if (rem >= 2 &&
	    ((p[0] >= 0x81 && p[0] <= 0x9f) ||
	     (p[0] >= 0xe0 && p[0] <= 0xfc)) &&
	    p[1] >= 0x40 && p[1] <= 0xfc && p[1] != 0x7f)
		return 2;
	return 1;
}

static int kana_count(const char *s, int len)
{
	int i = 0, n = 0;
	while (i < len) {
		i += sjis_step((const unsigned char *)s + i, len - i);
		n++;
	}
	return n;
}

/* JIS X 0208 ku5 ten (1..86) of a hiragana/katakana SJIS pair,
 * or 0 if the pair is not kana. Hiragana 82 9f..f1 = ten 1..83,
 * katakana 83 40..7e,80..96 = ten 1..86. */
static int kana_ten(unsigned char b1, unsigned char b2)
{
	if (b1 == 0x82 && b2 >= 0x9f && b2 <= 0xf1)
		return b2 - 0x9e;
	if (b1 == 0x83 && b2 >= 0x40 && b2 <= 0x7e)
		return b2 - 0x3f;
	if (b1 == 0x83 && b2 >= 0x80 && b2 <= 0x96)
		return b2 - 0x40;
	return 0;
}

static void ten_to_katakana(int ten, unsigned char *b1, unsigned char *b2)
{
	*b1 = 0x83;
	*b2 = (unsigned char)(ten <= 63 ? 0x3f + ten : 0x40 + ten);
}

/* halfwidth katakana base/mark by JIS ku5 ten (1..86);
 * same tables as libsj3anthy. */
static const unsigned char half_base[87] = {
	0,
	0xa7,0xb1,0xa8,0xb2,0xa9,0xb3,0xaa,0xb4,0xab,0xb5,	/* 1-10 */
	0xb6,0xb6,0xb7,0xb7,0xb8,0xb8,0xb9,0xb9,0xba,0xba,	/* 11-20 */
	0xbb,0xbb,0xbc,0xbc,0xbd,0xbd,0xbe,0xbe,0xbf,0xbf,	/* 21-30 */
	0xc0,0xc0,0xc1,0xc1,0xaf,0xc2,0xc2,0xc3,0xc3,0xc4,	/* 31-40 */
	0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xca,0xca,0xcb,	/* 41-50 */
	0xcb,0xcb,0xcc,0xcc,0xcc,0xcd,0xcd,0xcd,0xce,0xce,	/* 51-60 */
	0xce,0xcf,0xd0,0xd1,0xd2,0xd3,0xac,0xd4,0xad,0xd5,	/* 61-70 */
	0xae,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0,0xdc,0,		/* 71-80 */
	0,0xa6,0xdd,0xb3,0,0					/* 81-86 */
};
static const unsigned char half_mark[87] = {
	0,
	0,0,0,0,0,0,0,0,0,0,
	0,0xde,0,0xde,0,0xde,0,0xde,0,0xde,
	0,0xde,0,0xde,0,0xde,0,0xde,0,0xde,
	0,0xde,0,0xde,0,0,0xde,0,0xde,0,
	0xde,0,0,0,0,0,0,0xde,0xdf,0,
	0xde,0xdf,0,0xde,0xdf,0,0xde,0xdf,0,0xde,
	0xdf,0,0,0,0,0,0,0,0,0,
	0,0,0,0,0,0,0,0,0,0,
	0,0,0,0xde,0,0
};

/* Synthesize a special candidate (cand = NTH_*) from a segment
 * reading into out (NUL-terminated). Returns its byte length. */
static int special_surface(int cand, const char *reading, int rlen,
			   char *out)
{
	int i = 0, pos = 0;
	while (i < rlen) {
		const unsigned char *p =
			(const unsigned char *)reading + i;
		int step = sjis_step(p, rlen - i);
		int ten = (step == 2) ? kana_ten(p[0], p[1]) : 0;
		if (cand == NTH_HALFKANA_CANDIDATE && ten &&
		    half_base[ten]) {
			out[pos++] = (char)half_base[ten];
			if (half_mark[ten])
				out[pos++] = (char)half_mark[ten];
		} else if (cand == NTH_HALFKANA_CANDIDATE && step == 2 &&
			   p[0] == 0x81 &&
			   (p[1] == 0x42 || p[1] == 0x75 ||
			    p[1] == 0x76 || p[1] == 0x41 ||
			    p[1] == 0x45 || p[1] == 0x5b)) {
			/* 。「」、・ー -> ｡｢｣､･ｰ */
			out[pos++] = (char)(p[1] == 0x42 ? 0xa1 :
					    p[1] == 0x75 ? 0xa2 :
					    p[1] == 0x76 ? 0xa3 :
					    p[1] == 0x41 ? 0xa4 :
					    p[1] == 0x45 ? 0xa5 : 0xb0);
		} else if (cand == NTH_HIRAGANA_CANDIDATE && ten &&
			   p[0] == 0x83 && ten <= 83) {
			out[pos++] = (char)0x82;
			out[pos++] = (char)(0x9e + ten);
		} else if (cand == NTH_KATAKANA_CANDIDATE && ten &&
			   p[0] == 0x82) {
			unsigned char b1, b2;
			ten_to_katakana(ten, &b1, &b2);
			out[pos++] = (char)b1;
			out[pos++] = (char)b2;
		} else {
			memcpy(out + pos, p, (size_t)step);
			pos += step;
		}
		i += step;
	}
	out[pos] = '\0';
	return pos;
}

/* ---- candidate list mapping ---- */

struct cand_map {
	int nkept;			/* dictionary candidates kept */
	unsigned char core_idx[WRAP_MAX_CAND];
	int nspecial;			/* appended specials */
	signed char special[4];		/* NTH_* codes, in order */
};

static struct cand_map map_cache;

/* Segment reading range; -1 if no valid conversion / bad seg. */
static int segment_reading(int seg, const char **reading, int *rlen)
{
	int st, en;
	if (!wrap_valid || !initialized())
		return -1;
	if (mzcjr_segment_range(seg, &st, &en) != 0)
		return -1;
	*reading = wrap_reading + st;
	*rlen = en - st;
	return 0;
}

static int build_map_uncached(int seg, struct cand_map *map,
		     char specials[4][WRAP_MAX_INPUT * 2 + 1])
{
	static const signed char order[4] = {
		NTH_UNCONVERTED_CANDIDATE, NTH_HIRAGANA_CANDIDATE,
		NTH_KATAKANA_CANDIDATE, NTH_HALFKANA_CANDIDATE
	};
	const char *reading;
	int rlen, i, j, ncore;
	char surf[WRAP_SURF_MAX];

	if (segment_reading(seg, &reading, &rlen) != 0)
		return -1;
	for (i = 0; i < 4; i++)
		special_surface(order[i], reading, rlen, specials[i]);

	map->nkept = 0;
	map->nspecial = 0;
	ncore = mzcjr_candidate_count(seg);
	{
		int single_kana = (kana_count(reading, rlen) == 1);
		int kept_reading = 0;	/* surface == reading kept */
		for (i = 0; i < ncore && map->nkept < WRAP_MAX_CAND; i++) {
			int is_reading;
			if (mzcjr_get_candidate(seg, i, surf,
						sizeof(surf)) < 0)
				continue;
			is_reading = (rlen == (int)strlen(surf) &&
				      memcmp(surf, reading,
					     (size_t)rlen) == 0);
			if (i > 0) {
				/* drop core candidates that duplicate
				 * a special; they reappear in special
				 * order.  The chosen candidate
				 * (i == 0) always stays first.
				 * Single-kana segments keep the
				 * surface==reading candidate once
				 * (particle recovery path); the
				 * katakana duplicate is dropped. */
				int dup = 0;
				if (single_kana && is_reading &&
				    !kept_reading) {
					/* keep */
				} else {
					for (j = 0; j < 4; j++)
						if (strcmp(surf,
							   specials[j]) == 0)
							dup = 1;
				}
				if (dup)
					continue;
			}
			if (is_reading)
				kept_reading = 1;
			map->core_idx[map->nkept++] = (unsigned char)i;
		}
	}
	for (i = 0; i < 4; i++) {
		int dup = 0;
		for (j = 0; j < i; j++)
			if (strcmp(specials[i], specials[j]) == 0)
				dup = 1;
		for (j = 0; !dup && j < map->nkept; j++) {
			if (mzcjr_get_candidate(seg, map->core_idx[j],
						surf, sizeof(surf)) >= 0 &&
			    strcmp(surf, specials[i]) == 0)
				dup = 1;
		}
		if (!dup)
			map->special[map->nspecial++] = order[i];
	}
	return map->nkept + map->nspecial;
}

static int build_map(int seg, struct cand_map *map,
		     char specials[4][WRAP_MAX_INPUT * 2 + 1])
{
	int n;
	if (map_cache_seg == seg) {
		*map = map_cache;
		return map->nkept + map->nspecial;
	}
	n = build_map_uncached(seg, map, specials);
	if (n >= 0) {
		map_cache = *map;
		map_cache_seg = seg;
	}
	return n;
}

static int copy_out(const char *surf, char *buf, int buf_size)
{
	int len = (int)strlen(surf);
	if (len >= buf_size)
		len = buf_size - 1;	/* truncate, as libsj3anthy */
	memcpy(buf, surf, (size_t)len);
	buf[len] = '\0';
	return len;
}

/* ---- API ---- */

int anthy_set_string(anthy_context_t ac, const char *str)
{
	char out[WRAP_SURF_MAX];
	size_t len;
	(void)ac;
	if (!initialized() || !str)
		return -1;
	len = strlen(str);
	if (len == 0 || len > WRAP_MAX_INPUT)
		return -1;
	if (mzcjr_convert(str, out, sizeof(out)) < 0) {
		wrap_valid = 0;
		return -1;
	}
	memcpy(wrap_reading, str, len + 1);
	wrap_valid = 1;
	map_cache_seg = -1;
	return 0;
}

int anthy_get_stat(anthy_context_t ac, struct anthy_conv_stat *st)
{
	(void)ac;
	if (!initialized() || !st)
		return -1;
	st->nr_segment = wrap_valid ? mzcjr_segment_count() : 0;
	return 0;
}

int anthy_get_segment_stat(anthy_context_t ac, int seg,
			   struct anthy_segment_stat *ss)
{
	struct cand_map map;
	char specials[4][WRAP_MAX_INPUT * 2 + 1];
	const char *reading;
	int rlen, n;
	(void)ac;
	if (!ss || segment_reading(seg, &reading, &rlen) != 0)
		return -1;
	n = build_map(seg, &map, specials);
	if (n < 0)
		return -1;
	(void)n;
	ss->nr_candidate = map.nkept;
	ss->seg_len = kana_count(reading, rlen);
	return 0;
}

int anthy_get_segment(anthy_context_t ac, int seg, int cand,
		      char *buf, int buf_size)
{
	struct cand_map map;
	char specials[4][WRAP_MAX_INPUT * 2 + 1];
	const char *reading;
	int rlen, n;
	char surf[WRAP_SURF_MAX];
	(void)ac;
	if (!buf || buf_size <= 0 ||
	    segment_reading(seg, &reading, &rlen) != 0)
		return -1;
	if (cand < 0) {
		if (cand < NTH_HALFKANA_CANDIDATE)
			return -1;
		special_surface(cand, reading, rlen, surf);
		return copy_out(surf, buf, buf_size);
	}
	if (cand == 0) {
		/* candfast: chosen candidate is always core
		 * candidate 0; skip building the whole map.
		 * The map is built only when a candidate count
		 * or a non-first candidate is needed. */
		if (mzcjr_get_candidate(seg, 0, surf, sizeof(surf)) < 0)
			return -1;
		return copy_out(surf, buf, buf_size);
	}
	n = build_map(seg, &map, specials);
	if (n < 0 || cand >= map.nkept)
		return -1;
	if (mzcjr_get_candidate(seg, map.core_idx[cand],
				surf, sizeof(surf)) < 0)
		return -1;
	return copy_out(surf, buf, buf_size);
}

int anthy_resize_segment(anthy_context_t ac, int seg, int delta)
{
	const char *reading;
	int rlen;
	(void)ac;
	if (segment_reading(seg, &reading, &rlen) != 0 || delta == 0)
		return -1;
	map_cache_seg = -1;
	return mzcjr_resize_segment(seg, delta) > 0 ? 0 : -1;
}

int anthy_commit_segment(anthy_context_t ac, int seg, int cand)
{
	struct cand_map map;
	char specials[4][WRAP_MAX_INPUT * 2 + 1];
	const char *reading;
	int rlen, n;
	(void)ac;
	if (segment_reading(seg, &reading, &rlen) != 0)
		return -1;
	if (cand < 0) {
		/* Special candidates learn no word, but a resized
		 * segment still records its boundary. */
		char surf[WRAP_SURF_MAX];
		if (cand < NTH_HALFKANA_CANDIDATE)
			return -1;
		special_surface(cand, reading, rlen, surf);
		return mzcjr_learn_commit_surface(seg, surf);
	}
	n = build_map(seg, &map, specials);
	if (n < 0 || cand >= map.nkept)
		return -1;
	return mzcjr_learn_commit(seg, map.core_idx[cand]);
}
