/* test_mzcjr.c - libmzcjr comparison / behaviour test.
 * Runs on host gcc and under run68 (Human68k). All test strings
 * are Shift_JIS hex escapes so the source is encoding-proof.
 *
 * Usage: test_mzcjr <sample.dic> <real.dic|-> <study-path>
 * The study file is removed first if present. Prints one
 * "ok"/"FAIL" line per check and "ALL PASS" at the end.
 * Exit code 0 iff all checks pass.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mzcjr.h"
#include "anthy/anthy.h"

/* ---- stdio-backed I/O callbacks (test side only) ---- */
#define MAX_HANDLES 8
static FILE *handles[MAX_HANDLES];
static const char *study_path_arg;
static const char *user_path_arg;
static int study_open_count;	/* opens of the study file */
static int study_create_count;	/* open_rw(create) of the study file */
static int user_open_count;	/* opens of the user dictionary */

static int cb_open(const char *path) {
	int i;
	FILE *fp;
	if (study_path_arg && strcmp(path, study_path_arg) == 0)
		study_open_count++;
	if (user_path_arg && strcmp(path, user_path_arg) == 0)
		user_open_count++;
	fp = fopen(path, "rb");
	if (!fp) return -1;
	for (i = 0; i < MAX_HANDLES; i++) {
		if (!handles[i]) { handles[i] = fp; return i; }
	}
	fclose(fp);
	return -1;
}

static int cb_open_rw(const char *path, int create) {
	int i;
	FILE *fp;
	if (study_path_arg && strcmp(path, study_path_arg) == 0 &&
	    create)
		study_create_count++;
	fp = fopen(path, create ? "wb" : "r+b");
	if (!fp) return -1;
	for (i = 0; i < MAX_HANDLES; i++) {
		if (!handles[i]) { handles[i] = fp; return i; }
	}
	fclose(fp);
	return -1;
}

static long cb_seek(int handle, long offset, int mode) {
	if (handle < 0 || handle >= MAX_HANDLES || !handles[handle])
		return -1;
	if (fseek(handles[handle], offset,
		  mode == 0 ? SEEK_SET : mode == 1 ? SEEK_CUR : SEEK_END) != 0)
		return -1;
	return ftell(handles[handle]);
}

static long cb_read(int handle, void *buf, long len) {
	if (handle < 0 || handle >= MAX_HANDLES || !handles[handle])
		return -1;
	return (long)fread(buf, 1, (size_t)len, handles[handle]);
}

static long cb_write(int handle, const void *buf, long len) {
	if (handle < 0 || handle >= MAX_HANDLES || !handles[handle])
		return -1;
	return (long)fwrite(buf, 1, (size_t)len, handles[handle]);
}

static int cb_close(int handle) {
	if (handle < 0 || handle >= MAX_HANDLES || !handles[handle])
		return -1;
	fclose(handles[handle]);
	handles[handle] = NULL;
	return 0;
}

/* ---- check helpers ---- */
static int failures;

static void check(int cond, const char *name) {
	printf("%s %s\n", cond ? "ok  " : "FAIL", name);
	if (!cond) failures++;
}

static void check_convert(const char *yomi, const char *expect,
			  int expect_score, const char *name) {
	char out[256];
	int score = mzcjr_convert(yomi, out, sizeof(out));
	int ok = (strcmp(out, expect) == 0) &&
		 (expect_score < 0 || score == expect_score);
	printf("%s %s score=%d out=%s\n", ok ? "ok  " : "FAIL",
	       name, score, out);
	if (!ok) failures++;
}

static int find_candidate(int seg, const char *surf) {
	int i, n = mzcjr_candidate_count(seg);
	char buf[256];
	for (i = 0; i < n; i++) {
		if (mzcjr_get_candidate(seg, i, buf, sizeof(buf)) >= 0 &&
		    strcmp(buf, surf) == 0)
			return i;
	}
	return -1;
}

/* SJIS test strings */
#define Y_KYOU   "\x82\xAB\x82\xE5\x82\xA4\x82\xCD\x82\xA2\x82\xA2\x82\xC4\x82\xF1\x82\xAB\x82\xC5\x82\xB7" /* kyou wa ii tenki desu */
#define Y_KANJI_SENT "\x82\xA9\x82\xF1\x82\xB6\x82\xF0\x82\xD6\x82\xF1\x82\xA9\x82\xF1\x82\xB5\x82\xDC\x82\xB7" /* kanji wo henkan shimasu */
#define Y_HUMAN  "\x82\xD0\x82\xE3\x81\x5B\x82\xDC\x82\xF1\x82\xCC\x82\xB6\x82\xB5\x82\xE5\x82\xAA\x82\xB1\x82\xA4\x82\xBB\x82\xAD\x82\xC7\x82\xA4\x82\xB3\x82\xB7\x82\xE9" /* human no jisho ga... */
#define Y_KANJI  "\x82\xA9\x82\xF1\x82\xB6" /* kanji */
#define Y_SHUTO_SENT "\x82\xC9\x82\xD9\x82\xF1\x82\xCC\x82\xB5\x82\xE3\x82\xC6\x82\xCD\x82\xC6\x82\xA4\x82\xAB\x82\xE5\x82\xA4\x82\xC5\x82\xB7" /* nihon no shuto wa toukyou desu */
#define S_KANJI  "\x8A\xBF\x8E\x9A"
#define S_SHUTO  "\x8E\xF1\x93\x73"
#define Y_AME_SENT "\x82\xab\x82\xe5\x82\xa4\x82\xcd\x82\xa0\x82\xdf\x82\xc8\x82\xcc\x82\xc5\x82\xed\x82\xbd\x82\xb5\x82\xcd\x82\xa2\x82\xa6\x82\xc5\x82\xa0\x82\xbb\x82\xd1\x82\xdc\x82\xb7" /* kyou ha ame nanode watashi ha ie de asobimasu */
#define S_AME_NANODE "\x89\x4a\x82\xc8\x82\xcc\x82\xc5" /* ame nanode (rain) */
#define Y_KYOU_TENKI "\x82\xab\x82\xe5\x82\xa4\x82\xcd\x82\xc4\x82\xf1\x82\xab\x82\xaa" /* kyou ha tenki ga */
#define S_KI_HIRA "\x82\xab"		/* ki (hiragana) */
#define S_KI_KANJI "\x8b\x43"		/* ki (kanji) */
#define S_SAMPLE1 "\x8D\xA1\x93\xFA\x82\xCD\x97\xC7\x82\xA2\x93\x56\x8B\x43\x82\xC5\x82\xB7"
#define S_SAMPLE2 "\x8A\xBF\x8E\x9A\x82\xF0\x95\xCF\x8A\xB7\x82\xB5\x82\xDC\x82\xB7"
#define S_SAMPLE3 "\x48\x75\x6D\x61\x6E\x36\x38\x6B\x82\xCC\x8E\xAB\x8F\x91\x82\xAA\x8D\x82\x91\xAC\x93\xAE\x8D\xEC\x82\xB7\x82\xE9"
#define S_REAL1  "\x8D\xA1\x93\xFA\x82\xCD\x82\xA2\x82\xA2\x93\x56\x8B\x43\x82\xC5\x82\xB7"
#define S_REAL2  "\x8A\xB4\x82\xB6\x82\xF0\x95\xCF\x8A\xB7\x82\xB5\x82\xDC\x82\xB7" /* kanji(kanji=feeling) wo henkan shimasu */
#define S_REAL3  "\x83\x71\x83\x85\x81\x5B\x83\x7D\x83\x93\x82\xCC\x8E\xA9\x8F\x88\x82\xAA\x8D\x82\x91\xAC\x93\xAE\x8D\xEC\x82\xB7\x82\xE9"
#define S_HIRA_KANJI "\x82\xA9\x82\xF1\x82\xB6"
#define S_KATA_KANJI "\x83\x4A\x83\x93\x83\x57"
#define Y_MOKA   "\x82\xE0\x82\xA9"			/* moka */
#define S_MOKA   "\x96\x80\xE6\x64"			/* moka (surface) */
#define Y_KAZUWAI "\x82\xA9\x82\xB8\x82\xED\x82\xA2" /* kazuwai */
#define S_KAZUWAI "\x98\x61\x88\xE4"			/* kazuwai (surface) */
#define L_PROPER "\x8C\xC5\x97\x4C\x96\xBC\x8E\x8C" /* proper noun */
#define L_NOUN   "\x96\xBC\x8E\x8C"			/* noun */
#define L_VERB   "\x93\xAE\x8E\x8C"			/* verb */
#define Y_TEST   "\x82\xC4\x82\xB7\x82\xC6"		/* tesuto */
#define S_TEST   "\x8E\x8E\x8C\xB1"			/* shiken */
#define L_UNKNOWN "\x82\xD6\x82\xF1\x82\xC8\x95\x69\x8E\x8C" /* bogus label */

static int find_anthy_candidate(anthy_context_t ac, int seg,
				const char *surf) {
	struct anthy_segment_stat ss;
	int i;
	char buf[256];
	if (anthy_get_segment_stat(ac, seg, &ss) != 0) return -1;
	for (i = 0; i < ss.nr_candidate; i++) {
		if (anthy_get_segment(ac, seg, i, buf, sizeof(buf)) >= 0 &&
		    strcmp(buf, surf) == 0)
			return i;
	}
	return -1;
}

#define S_KANJI_FEEL "\x8A\xB4\x82\xB6" /* kanji (feeling) */
#define S_HALF_KANJI "\xB6\xDD\xBC\xDE" /* halfwidth kanji */
#define Y_YONDE_SENT "\x82\xa9\x82\xea\x82\xcd\x82\xd9\x82\xf1\x82\xf0\x82\xe6\x82\xf1\x82\xc5\x82\xa2\x82\xdc\x82\xb7" /* kare ha hon wo yonde imasu */
#define S_YONDE "\x93\xc7\x82\xf1\x82\xc5" /* yonde (read) */
#define Y_ANATA_DARE "\x82\xa0\x82\xc8\x82\xbd\x82\xcd\x82\xbe\x82\xea\x82\xc5\x82\xb7\x82\xa9" /* anata ha dare desu ka */
#define S_ANATA_DARE "\x82\xa0\x82\xc8\x82\xbd\x82\xcd\x82\xbe\x82\xea\x82\xc5\x82\xb7\x82\xa9" /* anata ha dare desu ka (surface) */
#define Y_TENKI_HARE "\x82\xab\x82\xe5\x82\xa4\x82\xcc\x82\xc4\x82\xf1\x82\xab\x82\xcd\x82\xcd\x82\xea\x82\xc5\x82\xb7" /* kyou no tenki ha hare desu */
#define S_TENKI_HARE "\x8d\xa1\x93\xfa\x82\xcc\x93\x56\x8b\x43\x82\xcd\x90\xb0\x82\xea\x82\xc5\x82\xb7" /* kyou no tenki ha hare desu (surface) */
#define Y_TENKI_HA "\x82\xc4\x82\xf1\x82\xab\x82\xcd" /* tenki ha */
#define Y_WATASHI_HA "\x82\xed\x82\xbd\x82\xb5\x82\xcd" /* watashi ha */
#define S_WATASHI "\x8e\x84"		/* watashi (kanji) */
#define S_WATASHI_HA "\x8e\x84\x82\xcd"	/* watashi ha (surface) */
#define S_TENKI "\x93\x56\x8b\x43"	/* tenki */
#define S_HA_HIRA "\x82\xcd"		/* ha (hiragana) */
#define S_HA_KATA "\x83\x6e"		/* ha (katakana) */
#define S_HA_LEAF "\x97\x74"		/* ha (leaf) */
#define S_ANATA_DARE_K "\x82\xa0\x82\xc8\x82\xbd\x82\xcd\x92\x4e\x82\xc5\x82\xb7\x82\xa9" /* anata ha dare desu ka (dare kanji) */
#define Y_DARE_DESUKA "\x82\xbe\x82\xea\x82\xc5\x82\xb7\x82\xa9" /* dare desu ka */

#define Y_LONG28 "\x82\xab\x82\xe5\x82\xa4\x82\xcd\x82\xa2\x82\xa2\x82\xc4\x82\xf1\x82\xab\x82\xc8\x82\xcc\x82\xc5\x82\xed\x82\xbd\x82\xb5\x82\xcd\x82\xb1\x82\xa4\x82\xa6\x82\xf1\x82\xf0\x82\xb3\x82\xf1\x82\xdb\x82\xb5\x82\xdc\x82\xb5\x82\xbd" /* 28 chars */
#define Y_VIDEO30 "\x82\xab\x82\xe5\x82\xa4\x82\xcd\x82\xa2\x82\xa2\x82\xc4\x82\xf1\x82\xab\x82\xbe\x82\xc1\x82\xbd\x82\xcc\x82\xc5\x82\xed\x82\xbd\x82\xb5\x82\xcd\x82\xbb\x82\xc6\x82\xd6\x82\xa0\x82\xbb\x82\xd1\x82\xc9\x82\xa2\x82\xab\x82\xdc\x82\xb5\x82\xbd" /* 30 chars */
#define Y_LONG64 "\x82\xab\x82\xe5\x82\xa4\x82\xcd\x82\xa2\x82\xa2\x82\xc4\x82\xf1\x82\xab\x82\xc8\x82\xcc\x82\xc5\x82\xed\x82\xbd\x82\xb5\x82\xcd\x82\xb1\x82\xa4\x82\xa6\x82\xf1\x82\xf0\x82\xb3\x82\xf1\x82\xdb\x82\xb5\x82\xc4\x82\xa9\x82\xe7\x82\xc6\x82\xe0\x82\xbe\x82\xbf\x82\xc6\x82\xa2\x82\xc1\x82\xb5\x82\xe5\x82\xc9\x82\xd0\x82\xe9\x82\xb2\x82\xcd\x82\xf1\x82\xf0\x82\xbd\x82\xd7\x82\xc4\x82\xbb\x82\xcc\x82\xa0\x82\xc6\x82\xc6\x82\xb5\x82\xe5\x82\xa9\x82\xf1\x82\xc5\x82\xd9\x82\xf1\x82\xf0\x82\xe6\x82\xf1\x82\xc5\x82\xa2" /* 64 chars, 128 bytes */
#define S_DARE_DESUKA "\x92\x4e\x82\xc5\x82\xb7\x82\xa9" /* dare desu ka (surface) */

static char *work_buf;

static int init_lib(const char *dict, const char *study,
		    const char *user) {
	mzcjr_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.dict_path = dict;
	cfg.user_dict_path = user;
	cfg.study_path = study;
	cfg.work_buf = work_buf;
	cfg.work_size = mzcjr_work_size();
	cfg.open = cb_open;
	cfg.open_rw = cb_open_rw;
	cfg.seek = cb_seek;
	cfg.read = cb_read;
	cfg.write = cb_write;
	cfg.close = cb_close;
	return mzcjr_init(&cfg);
}

int main(int argc, char **argv) {
	const char *sample = argc >= 2 ? argv[1] : "sample.dic";
	const char *real = argc >= 3 ? argv[2] : "-";
	const char *study = argc >= 4 ? argv[3] : "MLEARN.DAT";
	mzcjr_stats_t st;
	char out[256];
	int i, seg, cand;

	study_path_arg = study;
	remove(study);
	work_buf = malloc((size_t)mzcjr_work_size());
	if (!work_buf) return 2;
	printf("work_size=%ld version=%s\n", mzcjr_work_size(),
	       mzcjr_version());

	/* --- sample dictionary: known conversions/scores --- */
	check(init_lib(sample, NULL, NULL) == 0, "init sample");
	mzcjr_stats(&st);
	printf("sample pos=%d buckets=%d dict_size=%ld\n",
	       st.pos_count, st.bucket_count, st.dict_file_size);
	check(st.pos_count == 128 && st.bucket_count == 21,
	      "sample stats");
	check_convert(Y_KYOU, S_SAMPLE1, 11556, "sample1");
	check_convert(Y_KANJI_SENT, S_SAMPLE2, 8144, "sample2");
	check_convert(Y_HUMAN, S_SAMPLE3, 17064, "sample3");
	mzcjr_quit();

	if (strcmp(real, "-") == 0) {
		printf("real dictionary skipped\n");
		printf(failures ? "FAILURES=%d\n" : "ALL PASS\n", failures);
		return failures ? 1 : 0;
	}

	/* --- real dictionary + lazy study file (missing) --- */
	study_open_count = 0;
	study_create_count = 0;
	check(init_lib(real, study, NULL) == 0, "init real");
	check(study_open_count == 0, "study not opened at init");
	mzcjr_stats(&st);
	printf("real pos=%d buckets=%d dict_size=%ld max_bucket=%ld\n",
	       st.pos_count, st.bucket_count, st.dict_file_size,
	       st.max_bucket_size);
	check(st.pos_count == 160 && st.bucket_count == 3978,
	      "real stats");
	check(st.study_state == MZCJR_LAZY_PENDING, "study pending");
	check(st.user_dict_state == MZCJR_LAZY_NONE,
	      "user none without path");

	/* suppress_lazy: conversion must not touch the study file */
	mzcjr_suppress_lazy(1);
	check_convert(Y_KYOU, S_REAL1, 17257, "real1 suppressed");
	check(study_open_count == 0, "suppress_lazy blocks open");
	mzcjr_stats(&st);
	check(st.study_state == MZCJR_LAZY_PENDING,
	      "study still pending under suppress");
	mzcjr_suppress_lazy(0);

	/* first unsuppressed conversion lazy-opens (missing -> failed
	 * state retained, conversion continues) */
	check_convert(Y_KANJI_SENT, S_REAL2, 19098, "real2 pre-learn");
	check(study_open_count == 1, "lazy open at first conversion");
	mzcjr_stats(&st);
	check(st.study_state == MZCJR_LAZY_OPEN_FAILED,
	      "missing study recorded as open-failed");
	check_convert(Y_HUMAN, S_REAL3, 37732, "real3");
	mzcjr_stats(&st);
	printf("last_read=%ld last_seeks=%ld\n",
	       st.last_read_bytes, st.last_seeks);

	/* --- candidate list --- */
	mzcjr_convert(Y_KANJI, out, sizeof(out));
	check(mzcjr_segment_count() >= 1, "segments exist");
	cand = find_candidate(0, S_KANJI);
	check(cand > 0, "candidate list contains kanji");
	check(find_candidate(0, S_HIRA_KANJI) >= 0,
	      "candidate list contains hiragana special");
	check(find_candidate(0, S_KATA_KANJI) >= 0,
	      "candidate list contains katakana special");
	printf("candidates seg0=%d kanji_at=%d\n",
	       mzcjr_candidate_count(0), cand);

	/* --- segment resize: shuto --- */
	mzcjr_convert(Y_SHUTO_SENT, out, sizeof(out));
	printf("shuto before out=%s segments=%d\n", out,
	       mzcjr_segment_count());
	seg = -1;
	for (i = 0; i < mzcjr_segment_count(); i++) {
		/* try expanding each segment by one kana */
		if (mzcjr_resize_segment(i, 1) > 0 &&
		    find_candidate(i, S_SHUTO) >= 0) {
			seg = i;
			break;
		}
		mzcjr_convert(Y_SHUTO_SENT, out, sizeof(out));
	}
	check(seg >= 0, "resize exposes shuto candidate");
	if (seg >= 0) {
		char buf[256];
		mzcjr_get_candidate(seg, 0, buf, sizeof(buf));
		printf("shuto seg=%d first=%s segments=%d\n", seg, buf,
		       mzcjr_segment_count());
		check(strcmp(buf, S_SHUTO) == 0,
		      "resized segment first candidate is shuto");
	}

	/* --- learning: commit kanji, file created, persists --- */
	mzcjr_convert(Y_KANJI_SENT, out, sizeof(out));
	cand = find_candidate(0, S_KANJI);
	check(cand > 0, "kanji candidate before learn");
	check(mzcjr_learn_commit(0, cand) == 0, "learn commit");
	check(study_create_count >= 1, "study file created on save");
	mzcjr_stats(&st);
	check(st.study_entries >= 1 && !st.study_dirty,
	      "study saved and clean");
	check(mzcjr_flush() == 0, "flush when clean");
	mzcjr_quit();

	study_open_count = 0;
	check(init_lib(real, study, NULL) == 0, "re-init real");
	check(study_open_count == 0, "study lazy after re-init");
	check_convert(Y_KANJI_SENT, S_SAMPLE2, -1,
		      "learned kanji promoted after reload");
	mzcjr_stats(&st);
	check(st.study_state == MZCJR_LAZY_LOADED, "study loaded");
	check(st.study_entries >= 1, "study entries reloaded");
	mzcjr_quit();

	/* --- user dictionary --- */
	{
		const char *user = "MUSERDIC.TXT";
		FILE *fp;
		user_path_arg = user;
		remove(user);
		user_open_count = 0;
		check(init_lib(real, NULL, user) == 0, "init user");
		check(user_open_count == 0, "user not opened at init");
		mzcjr_stats(&st);
		check(st.user_dict_state == MZCJR_LAZY_PENDING,
		      "user pending");
		/* suppress: no open, no file creation, add refused */
		mzcjr_suppress_lazy(1);
		check_convert(Y_KYOU, S_REAL1, 17257,
			      "real1 user suppressed");
		check(user_open_count == 0, "suppress blocks user open");
		fp = fopen(user, "rb");
		check(fp == NULL, "user file not created under suppress");
		if (fp) fclose(fp);
		check(mzcjr_add_word(Y_MOKA, S_MOKA, NULL) == -2,
		      "add refused under suppress");
		mzcjr_suppress_lazy(0);
		/* first conversion creates an empty file */
		check_convert(Y_KYOU, S_REAL1, 17257,
			      "real1 empty user dict");
		mzcjr_stats(&st);
		check(st.user_dict_state == MZCJR_LAZY_LOADED &&
		      st.user_dict_entries == 0,
		      "user file created empty");
		fp = fopen(user, "rb");
		check(fp != NULL, "user file exists after lazy load");
		if (fp) fclose(fp);
		/* register: label omitted / proper noun / unknown */
		check(mzcjr_add_word(Y_MOKA, S_MOKA, NULL) == 0,
		      "add word label omitted");
		check(mzcjr_add_word(Y_KAZUWAI, S_KAZUWAI,
				     L_PROPER) == 0,
		      "add word proper noun");
		check(mzcjr_add_word(Y_TEST, S_TEST, L_UNKNOWN) == 0,
		      "add word unknown label as noun");
		mzcjr_stats(&st);
		check(st.user_dict_entries == 3 && !st.user_dict_dirty,
		      "user entries saved");
		check_convert(Y_MOKA, S_MOKA, -1, "user word first");
		mzcjr_convert(Y_MOKA, out, sizeof(out));
		check(find_candidate(0, S_MOKA) == 0,
		      "user word candidate 0");
		check_convert(Y_KAZUWAI, S_KAZUWAI, -1,
			      "proper noun first");
		check_convert(Y_TEST, S_TEST, -1,
			      "unknown-label word first");
		/* unknown label was rewritten as noun */
		{
			char buf[512];
			size_t n = 0;
			fp = fopen(user, "rb");
			if (fp) {
				n = fread(buf, 1, sizeof(buf) - 1, fp);
				fclose(fp);
			}
			buf[n] = '\0';
			check(strstr(buf, L_NOUN) != NULL &&
			      strstr(buf, L_UNKNOWN) == NULL,
			      "unknown label rewritten as noun");
			check(strstr(buf, L_PROPER) != NULL,
			      "proper label preserved");
		}
		mzcjr_quit();

		/* persistence + delete; add before any conversion
		 * (lazy not yet loaded) must not lose existing words */
		user_open_count = 0;
		check(init_lib(real, NULL, user) == 0, "re-init user");
		check(mzcjr_add_word(Y_TEST, S_TEST, L_VERB) == 0,
		      "add before lazy load updates label");
		mzcjr_stats(&st);
		check(st.user_dict_entries == 3,
		      "existing words kept after early add");
		check_convert(Y_MOKA, S_MOKA, -1,
			      "user word persists after reload");
		check(mzcjr_delete_word(Y_MOKA, S_MOKA, NULL) == 0,
		      "delete word");
		check(mzcjr_delete_word(Y_MOKA, S_MOKA, NULL) == -4,
		      "delete missing word");
		mzcjr_convert(Y_MOKA, out, sizeof(out));
		check(find_candidate(0, S_MOKA) < 0,
		      "deleted word gone from candidates");
		mzcjr_quit();
		check(init_lib(real, NULL, user) == 0,
		      "re-init after delete");
		mzcjr_convert(Y_MOKA, out, sizeof(out));
		check(find_candidate(0, S_MOKA) < 0,
		      "deletion persists after reload");
		check_convert(Y_KAZUWAI, S_KAZUWAI, -1,
			      "other user words remain");
		mzcjr_quit();

		/* overflow: 600 entries in file, table holds 512 */
		fp = fopen(user, "wb");
		check(fp != NULL, "write overflow user dict");
		if (fp) {
			for (i = 0; i < 600; i++)
				fprintf(fp, "a%03d\tX%03d\n", i, i);
			fclose(fp);
		}
		check(init_lib(real, NULL, user) == 0, "init overflow");
		mzcjr_convert(Y_KYOU, out, sizeof(out));
		mzcjr_stats(&st);
		printf("overflow entries=%d truncated=%d\n",
		       st.user_dict_entries, st.user_dict_truncated);
		check(st.user_dict_entries == 512 &&
		      st.user_dict_truncated == 1,
		      "overflow truncated at 512");
		check(mzcjr_add_word(Y_MOKA, S_MOKA, NULL) == -3,
		      "add refused when full");
		mzcjr_quit();
		remove(user);
		user_path_arg = NULL;
	}

	/* --- Anthy-compatible wrapper --- */
	{
		const char *user = "MUSERDIC.TXT";
		anthy_context_t ac;
		struct anthy_conv_stat cs;
		struct anthy_segment_stat ss;
		char buf[256];
		int ncand, dup;
		user_path_arg = user;
		remove(user);
		check(anthy_init() != 0, "anthy_init before mzcjr_init");
		check(anthy_create_context() == NULL,
		      "anthy context NULL before init");
		/* study file still holds the learned kanji from above */
		check(init_lib(real, study, user) == 0, "init anthy");
		check(anthy_init() == 0, "anthy_init after mzcjr_init");
		ac = anthy_create_context();
		check(ac != NULL, "anthy context");
		anthy_context_set_encoding(ac, ANTHY_SJIS_ENCODING);
		anthy_context_set_encoding(ac, ANTHY_EUC_JP_ENCODING);
		/* encoding is recorded only; strings stay Shift_JIS */
		check(mzcjr_add_word(Y_MOKA, S_MOKA, NULL) == 0,
		      "anthy user word add");

		check(anthy_set_string(ac, Y_KANJI_SENT) == 0,
		      "anthy set_string");
		check(anthy_get_stat(ac, &cs) == 0 && cs.nr_segment >= 2,
		      "anthy nr_segment");
		check(anthy_get_segment_stat(ac, 0, &ss) == 0 &&
		      ss.seg_len == 3 && ss.nr_candidate == 3,
		      "anthy segment stat seg_len=3");
		ncand = ss.nr_candidate;
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_KANJI) == 0,
		      "anthy candidate 0 is learned kanji");
		cand = find_anthy_candidate(ac, 0, S_KANJI_FEEL);
		check(cand > 0, "anthy candidates contain feeling");
		printf("anthy segments=%d seg0_candidates=%d feeling_at=%d\n",
		       cs.nr_segment, ncand, cand);
		/* special candidates via negative indices */
		anthy_get_segment(ac, 0, NTH_UNCONVERTED_CANDIDATE,
				  buf, sizeof(buf));
		check(strcmp(buf, S_HIRA_KANJI) == 0,
		      "anthy unconverted candidate");
		anthy_get_segment(ac, 0, NTH_HIRAGANA_CANDIDATE,
				  buf, sizeof(buf));
		check(strcmp(buf, S_HIRA_KANJI) == 0,
		      "anthy hiragana candidate");
		anthy_get_segment(ac, 0, NTH_KATAKANA_CANDIDATE,
				  buf, sizeof(buf));
		check(strcmp(buf, S_KATA_KANJI) == 0,
		      "anthy katakana candidate");
		anthy_get_segment(ac, 0, NTH_HALFKANA_CANDIDATE,
				  buf, sizeof(buf));
		check(strcmp(buf, S_HALF_KANJI) == 0,
		      "anthy halfkana candidate");
		/* specials are not part of the candidate list
		 * (nr_candidate counts dictionary candidates only,
		 * as MoFEP's shared conversion code expects) */
		check(find_anthy_candidate(ac, 0, S_HIRA_KANJI) < 0 &&
		      find_anthy_candidate(ac, 0, S_KATA_KANJI) < 0 &&
		      find_anthy_candidate(ac, 0, S_HALF_KANJI) < 0,
		      "anthy specials not in candidate list");
		dup = 0;
		for (i = 0; i < ncand && !dup; i++) {
			char a[256], b[256];
			int j;
			anthy_get_segment(ac, 0, i, a, sizeof(a));
			for (j = i + 1; j < ncand; j++) {
				anthy_get_segment(ac, 0, j, b, sizeof(b));
				if (strcmp(a, b) == 0) dup = 1;
			}
		}
		check(!dup, "anthy candidates have no duplicates");
		check(anthy_get_segment(ac, 0, ncand, buf,
					sizeof(buf)) == -1,
		      "anthy candidate out of range");

		/* commit feeling -> learning reflected and persisted */
		check(anthy_commit_segment(ac, 0, cand) == 0,
		      "anthy commit feeling");
		check(anthy_set_string(ac, Y_KANJI_SENT) == 0,
		      "anthy set_string after commit");
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_KANJI_FEEL) == 0,
		      "anthy learned candidate promoted");
		/* committing specials learns nothing */
		check(anthy_commit_segment(ac, 0,
					   NTH_HALFKANA_CANDIDATE) == 0 &&
		      anthy_commit_segment(ac, 0,
					   NTH_KATAKANA_CANDIDATE) == 0,
		      "anthy commit specials");
		check(anthy_set_string(ac, Y_KANJI_SENT) == 0,
		      "anthy set_string after special commit");
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_KANJI_FEEL) == 0,
		      "anthy special commit not learned");
		anthy_quit();
		check(anthy_init() != 0, "anthy_init after anthy_quit");
		check(init_lib(real, study, user) == 0, "re-init anthy");
		ac = anthy_create_context();
		check(anthy_set_string(ac, Y_KANJI_SENT) == 0,
		      "anthy set_string after reload");
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_KANJI_FEEL) == 0,
		      "anthy learning persists after reload");

		/* user-dictionary word appears as candidate 0 */
		check(anthy_set_string(ac, Y_MOKA) == 0,
		      "anthy set_string user word");
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_MOKA) == 0,
		      "anthy user word candidate 0");
		check(anthy_get_segment_stat(ac, 0, &ss) == 0 &&
		      ss.seg_len == 2, "anthy user word seg_len=2");

		/* resize exposes shuto, seg_len follows */
		seg = -1;
		for (i = 0; i < 8 && seg < 0; i++) {
			if (anthy_set_string(ac, Y_SHUTO_SENT) != 0)
				break;
			anthy_get_stat(ac, &cs);
			if (i >= cs.nr_segment) break;
			if (anthy_resize_segment(ac, i, 1) == 0 &&
			    find_anthy_candidate(ac, i, S_SHUTO) >= 0)
				seg = i;
		}
		check(seg >= 0, "anthy resize exposes shuto");
		if (seg >= 0) {
			anthy_get_segment(ac, seg, 0, buf, sizeof(buf));
			check(strcmp(buf, S_SHUTO) == 0,
			      "anthy resized first candidate is shuto");
			check(anthy_get_segment_stat(ac, seg, &ss) == 0 &&
			      ss.seg_len == 3,
			      "anthy resized seg_len=3");
		}
		check(anthy_resize_segment(ac, 0, 0) == -1,
		      "anthy resize delta 0 fails");

		/* resize over a span with no dictionary entry
		 * (ame -> ame-na -> ame-nano -> ame-nanode) must
		 * still move the boundary, synthesizing head+suffix
		 * candidates; regression for the MoFEP/M report
		 * where extend failed repeatedly */
		check(anthy_set_string(ac, Y_AME_SENT) == 0,
		      "anthy set_string ame sentence");
		check(anthy_resize_segment(ac, 2, 1) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 3,
		      "anthy resize ame-na seg_len=3");
		check(anthy_resize_segment(ac, 2, 1) == 0 &&
		      anthy_resize_segment(ac, 2, 1) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 5,
		      "anthy resize ame-nanode seg_len=5");
		anthy_get_segment(ac, 2, 0, buf, sizeof(buf));
		check(strcmp(buf, S_AME_NANODE) == 0,
		      "anthy resized ame-nanode first candidate");

		/* shrink the first segment to a single kana
		 * (kyou -> kyo -> ki): many single-kanji
		 * candidates; regression for the MoFEP/M report
		 * where candidate drawing became extremely slow
		 * (candidate list / map rebuilt per candidate,
		 * and the resize rescan read the whole chunk
		 * group for a short target span) */
		check(anthy_set_string(ac, Y_KYOU_TENKI) == 0,
		      "anthy set_string kyou tenki");
		check(anthy_resize_segment(ac, 0, -1) == 0 &&
		      anthy_get_segment_stat(ac, 0, &ss) == 0 &&
		      ss.seg_len == 2,
		      "anthy shrink kyo seg_len=2");
		check(anthy_resize_segment(ac, 0, -1) == 0 &&
		      anthy_get_segment_stat(ac, 0, &ss) == 0 &&
		      ss.seg_len == 1 && ss.nr_candidate == 29,
		      "anthy shrink ki seg_len=1 candidates=29");
		anthy_get_segment(ac, 0, 0, buf, sizeof(buf));
		check(strcmp(buf, S_KI_HIRA) == 0,
		      "anthy shrunk ki first candidate");
		check(find_anthy_candidate(ac, 0, S_KI_KANJI) == 1,
		      "anthy shrunk ki second candidate");
		/* repeated candidate fetches (drawing) stay
		 * consistent through the caches */
		{
			int ok = 1, j;
			for (j = 0; j < 50; j++) {
				if (anthy_get_segment_stat(ac, 0, &ss) != 0 ||
				    ss.nr_candidate != 29)
					ok = 0;
				if (anthy_get_segment(ac, 0, 1, buf,
						      sizeof(buf)) < 0 ||
				    strcmp(buf, S_KI_KANJI) != 0)
					ok = 0;
			}
			check(ok, "anthy ki candidates stable over redraws");
		}
		anthy_release_context(ac);
		anthy_quit();
		remove(user);
		user_path_arg = NULL;
	}


	/* --- segment-boundary learning (bonus method) --- */
	{
		const char *bstudy = "MLEARNB.DAT";
		anthy_context_t ac;
		struct anthy_segment_stat ss;
		struct anthy_conv_stat cs;
		char buf[256];
		FILE *fp;
		study_path_arg = bstudy;
		remove(bstudy);
		/* old-format study file (word lines only) loads */
		fp = fopen(bstudy, "wb");
		check(fp != NULL, "write old-format study file");
		if (fp) {
			fprintf(fp, "%s\t%s\t4000\n", Y_KANJI, S_KANJI);
			fclose(fp);
		}
		check(init_lib(real, bstudy, NULL) == 0,
		      "init boundary");
		check_convert(Y_KANJI_SENT, S_SAMPLE2, -1,
			      "old-format word learning loads");
		mzcjr_stats(&st);
		check(st.boundary_entries == 0,
		      "no boundary entries in old format");
		ac = anthy_create_context();
		/* resize ame -> ame-nanode and commit: boundary
		 * + word learning recorded as a set */
		check(anthy_set_string(ac, Y_AME_SENT) == 0,
		      "boundary set_string ame");
		check(anthy_resize_segment(ac, 2, 1) == 0 &&
		      anthy_resize_segment(ac, 2, 1) == 0 &&
		      anthy_resize_segment(ac, 2, 1) == 0,
		      "boundary resize ame-nanode");
		anthy_get_segment(ac, 2, 0, buf, sizeof(buf));
		check(strcmp(buf, S_AME_NANODE) == 0,
		      "boundary resized first candidate");
		check(anthy_commit_segment(ac, 2, 0) == 0,
		      "boundary commit ame-nanode");
		mzcjr_stats(&st);
		check(st.boundary_entries == 1 && !st.study_dirty,
		      "boundary entry recorded and saved");
		/* reconversion reproduces the boundary */
		check(anthy_set_string(ac, Y_AME_SENT) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 5,
		      "boundary reproduced seg_len=5");
		anthy_get_segment(ac, 2, 0, buf, sizeof(buf));
		check(strcmp(buf, S_AME_NANODE) == 0,
		      "boundary reproduced surface");
		/* unrelated sentence unchanged */
		check_convert(Y_KYOU, S_REAL1, 17257,
			      "boundary normal sentence unchanged");
		anthy_quit();
		/* persists after reload */
		check(init_lib(real, bstudy, NULL) == 0,
		      "re-init boundary");
		ac = anthy_create_context();
		check(anthy_set_string(ac, Y_AME_SENT) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 5,
		      "boundary persists after reload");
		anthy_get_segment(ac, 2, 0, buf, sizeof(buf));
		check(strcmp(buf, S_AME_NANODE) == 0,
		      "boundary surface persists after reload");
		/* yonde type: surface outside the rescan cap is
		 * injected directly from the boundary entry */
		seg = -1;
		for (i = 0; i < 8 && seg < 0; i++) {
			if (anthy_set_string(ac, Y_YONDE_SENT) != 0)
				break;
			anthy_get_stat(ac, &cs);
			if (i >= cs.nr_segment) break;
			if (anthy_resize_segment(ac, i, 1) == 0 &&
			    find_anthy_candidate(ac, i, S_YONDE) >= 0)
				seg = i;
		}
		check(seg >= 0, "boundary resize exposes yonde");
		if (seg >= 0) {
			cand = find_anthy_candidate(ac, seg, S_YONDE);
			check(anthy_commit_segment(ac, seg, cand) == 0,
			      "boundary commit yonde");
			check(anthy_set_string(ac, Y_YONDE_SENT) == 0,
			      "boundary set_string yonde again");
			anthy_get_stat(ac, &cs);
			seg = -1;
			for (i = 0; i < cs.nr_segment; i++) {
				anthy_get_segment(ac, i, 0, buf,
						  sizeof(buf));
				if (strcmp(buf, S_YONDE) == 0)
					seg = i;
			}
			check(seg >= 0,
			      "boundary yonde reproduced");
		}
		/* reverse resize decays the old boundary */
		check(anthy_set_string(ac, Y_AME_SENT) == 0 &&
		      anthy_resize_segment(ac, 2, -3) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 2,
		      "boundary reverse resize ame");
		check(anthy_commit_segment(ac, 2, 0) == 0,
		      "boundary reverse commit");
		check(anthy_set_string(ac, Y_AME_SENT) == 0 &&
		      anthy_get_segment_stat(ac, 2, &ss) == 0 &&
		      ss.seg_len == 2,
		      "boundary reverse reproduced seg_len=2");
		anthy_quit();
		/* file holds word lines and 4-field boundary lines */
		{
			char fbuf[1024];
			size_t n = 0;
			fp = fopen(bstudy, "rb");
			if (fp) {
				n = fread(fbuf, 1, sizeof(fbuf) - 1, fp);
				fclose(fp);
			}
			fbuf[n] = '\0';
			check(strstr(fbuf, S_KANJI) != NULL,
			      "study file keeps word lines");
			/* boundary line ends with next-head field */
			check(strstr(fbuf, "\t\x82\xc8\x82\xcc\n") != NULL,
			      "study file has boundary line");
		}
		remove(bstudy);
		study_path_arg = study;
	}

	/* --- ha-particle fixes: kakari matrix correction,
	 * single-kana candidate, kana-particle learning,
	 * competitor decay recovery, chunk-boundary loading --- */
	{
		const char *hstudy = "MLEARNH.DAT";
		anthy_context_t ac;
		struct anthy_conv_stat cs;
		char buf[256];
		FILE *fp;
		int hseg;
		study_path_arg = hstudy;
		remove(hstudy);
		check(init_lib(real, hstudy, NULL) == 0, "init ha");
		/* context cases that used to become ha->leaf */
		check_convert(Y_ANATA_DARE, S_ANATA_DARE, -1,
			      "ha anata ha dare desu ka");
		check_convert(Y_TENKI_HARE, S_TENKI_HARE, -1,
			      "ha kyou no tenki ha hare desu");
		check_convert(Y_KYOU, S_REAL1, 17257,
			      "ha normal sentence unchanged");
		/* single-kana segment keeps hiragana candidate */
		ac = anthy_create_context();
		check(anthy_set_string(ac, Y_TENKI_HA) == 0,
		      "ha set_string tenki ha");
		anthy_get_stat(ac, &cs);
		hseg = -1;
		cand = -1;
		for (i = 0; i < cs.nr_segment; i++) {
			int c = find_anthy_candidate(ac, i, S_HA_HIRA);
			if (c >= 0) { hseg = i; cand = c; break; }
		}
		check(hseg >= 0, "ha hiragana in candidate list");
		if (hseg >= 0)
			check(find_anthy_candidate(ac, hseg,
						   S_HA_KATA) < 0,
			      "ha katakana not in candidate list");
		/* committing it learns ha->ha with bonus 500 */
		if (hseg >= 0)
			check(anthy_commit_segment(ac, hseg, cand) == 0,
			      "ha commit hiragana candidate");
		anthy_quit();
		{
			char fbuf[512];
			size_t n = 0;
			fp = fopen(hstudy, "rb");
			if (fp) {
				n = fread(fbuf, 1, sizeof(fbuf) - 1, fp);
				fclose(fp);
			}
			fbuf[n] = '\0';
			check(strstr(fbuf, S_HA_HIRA "\t" S_HA_HIRA
				     "\t500\n") != NULL,
			      "ha kana particle learned at 500");
		}
		remove(hstudy);

		/* recovery from an existing ha->leaf 8000 entry
		 * (user's MLEARN.DAT state): load clamp to 1000
		 * plus the matrix correction already restores
		 * watashi ha; committing ha decays leaf away */
		fp = fopen(hstudy, "wb");
		check(fp != NULL, "ha write poisoned study file");
		if (fp) {
			fprintf(fp, "%s\t%s\t8000\n",
				"\x82\xed\x82\xbd\x82\xb5", S_WATASHI);
			fprintf(fp, "%s\t%s\t8000\n",
				S_HA_HIRA, S_HA_LEAF);
			fprintf(fp, "%s\t%s\t8000\n",
				"\x82\xc4\x82\xf1\x82\xab", S_TENKI);
			fprintf(fp, "%s\t%s\t8000\n",
				Y_DARE_DESUKA, S_DARE_DESUKA);
			fclose(fp);
		}
		check(init_lib(real, hstudy, NULL) == 0,
		      "ha init poisoned study");
		check_convert(Y_WATASHI_HA, S_WATASHI_HA, -1,
			      "ha poisoned study clamped on load");
		ac = anthy_create_context();
		check(anthy_set_string(ac, Y_WATASHI_HA) == 0,
		      "ha set_string watashi ha");
		anthy_get_stat(ac, &cs);
		hseg = -1;
		cand = -1;
		for (i = 0; i < cs.nr_segment; i++) {
			int c = find_anthy_candidate(ac, i, S_HA_HIRA);
			if (c >= 0) { hseg = i; cand = c; break; }
		}
		check(hseg >= 0, "ha recovery candidate exists");
		if (hseg >= 0)
			check(anthy_commit_segment(ac, hseg, cand) == 0,
			      "ha recovery commit ha");
		check_convert(Y_WATASHI_HA, S_WATASHI_HA, -1,
			      "ha recovered after commit");
		/* learned context (dare desu ka) still favours
		 * leaf at first; re-picking ha a few times must
		 * bring it back (kana cap 2000, step 500) */
		{
			int round, ok = 1;
			for (round = 0; round < 3; round++) {
				if (anthy_set_string(ac,
						     Y_ANATA_DARE) != 0)
					ok = 0;
				anthy_get_stat(ac, &cs);
				hseg = -1;
				cand = -1;
				for (i = 0; i < cs.nr_segment; i++) {
					int c = find_anthy_candidate(
						ac, i, S_HA_HIRA);
					if (c >= 0) {
						hseg = i;
						cand = c;
						break;
					}
				}
				if (hseg < 0 ||
				    anthy_commit_segment(ac, hseg,
							 cand) != 0)
					ok = 0;
			}
			check(ok, "ha re-pick in learned context");
		}
		check_convert(Y_ANATA_DARE, S_ANATA_DARE, -1,
			      "ha recovered in learned context");
		anthy_quit();
		{
			char fbuf[512];
			size_t n = 0;
			fp = fopen(hstudy, "rb");
			if (fp) {
				n = fread(fbuf, 1, sizeof(fbuf) - 1, fp);
				fclose(fp);
			}
			fbuf[n] = '\0';
			check(strstr(fbuf, S_HA_LEAF) == NULL,
			      "ha leaf entry decayed out of file");
			check(strstr(fbuf, S_HA_HIRA "\t" S_HA_HIRA
				     "\t2000\n") != NULL,
			      "ha recovery entry saved at kana cap");
		}
		remove(hstudy);

		/* chunk-boundary loading: lines crossing the
		 * 256-byte read chunk, a line ending exactly at
		 * the boundary, and a final line with no newline
		 * must all load intact */
		fp = fopen(hstudy, "wb");
		check(fp != NULL, "ha write chunk study file");
		if (fp) {
			int expect = 0;
			long off = 0;
			for (i = 0; off + 15 <= 240; i++) {
				fprintf(fp, "f%03d\tF%03d\t4000\n",
					i, i);
				off += 15;
				expect++;
			}
			/* pad line ending exactly at 256 */
			fprintf(fp, "pppppppp\tP\t4000\n");
			off += 16;
			expect++;
			/* target line crossing no boundary yet;
			 * pad to 512 then a crossing line */
			fprintf(fp, "%s\t%s\t4000\n", Y_KANJI, S_KANJI);
			off += 17;
			expect++;
			for (i = 0; off + 15 <= 483; i++) {
				fprintf(fp, "g%03d\tG%03d\t4000\n",
					i, i);
				off += 15;
				expect++;
			}
			/* pad to 505, then a line crossing 512 */
			fprintf(fp, "qqqqqqqqqqqqqq\tQ\t4000\n");
			off += 22;
			expect++;
			fprintf(fp, "rrrrrrrrrr\tR\t4000\n");
			off += 18;
			expect++;
			/* final line, no newline */
			fprintf(fp, "%s\t%s\t500", S_HA_HIRA, S_HA_HIRA);
			expect++;
			fclose(fp);
			check(off > 512, "ha chunk file spans chunks");
			check(init_lib(real, hstudy, NULL) == 0,
			      "ha init chunk study");
			check_convert(Y_KANJI_SENT, S_SAMPLE2, -1,
				      "ha chunk target entry loads");
			mzcjr_stats(&st);
			printf("chunk study entries=%d expect=%d\n",
			       st.study_entries, expect);
			check(st.study_entries == expect,
			      "ha chunk all entries load");
			/* force a write-back, then reload */
			check(mzcjr_learn_add(Y_TEST, S_TEST) == 0,
			      "ha chunk learn add");
			expect++;
			mzcjr_quit();
			/* write-back must not damage the entries */
			check(init_lib(real, hstudy, NULL) == 0,
			      "ha re-init chunk study");
			check_convert(Y_KANJI_SENT, S_SAMPLE2, -1,
				      "ha chunk entry survives reload");
			mzcjr_stats(&st);
			check(st.study_entries == expect,
			      "ha chunk entries survive reload");
			mzcjr_quit();
		}
		remove(hstudy);
		study_path_arg = study;

		/* user dictionary: same chunk-boundary pattern */
		{
			const char *u2 = "MUSER2.TXT";
			user_path_arg = u2;
			remove(u2);
			fp = fopen(u2, "wb");
			check(fp != NULL, "ha write chunk user dict");
			if (fp) {
				for (i = 0; i < 19; i++)
					fprintf(fp, "u%03d\tU%03d\tX\n",
						i, i);
				/* 247 bytes so far: this line
				 * crosses the 256 boundary */
				fprintf(fp, "%s\t%s\n", Y_MOKA, S_MOKA);
				fprintf(fp, "%s\t%s", Y_TEST, S_TEST);
				fclose(fp);
			}
			check(init_lib(real, NULL, u2) == 0,
			      "ha init chunk user dict");
			check_convert(Y_MOKA, S_MOKA, -1,
				      "ha chunk user word loads");
			mzcjr_stats(&st);
			check(st.user_dict_entries == 21,
			      "ha chunk user entries load");
			check_convert(Y_TEST, S_TEST, -1,
				      "ha chunk user final line loads");
			mzcjr_quit();
			remove(u2);
			user_path_arg = NULL;
		}
		(void)buf;
	}

	/* --- long input: lattice node exhaustion used to make
	 * the tail single-kana segments and block resizing
	 * (28+ chars). Two-pass allocation + 1024 nodes. --- */
	{
		static const char *longs[3] = {
			Y_LONG28, Y_VIDEO30, Y_LONG64
		};
		static const char *names[3] = {
			"long28", "video30", "long64"
		};
		check(init_lib(real, NULL, NULL) == 0, "init long");
		for (i = 0; i < 3; i++) {
			int nseg, a, b, tail_single = 0, j;
			char msg[128];
			mzcjr_convert(longs[i], out, sizeof(out));
			nseg = mzcjr_segment_count();
			for (j = nseg - 3; j < nseg; j++) {
				if (j < 0) continue;
				mzcjr_segment_range(j, &a, &b);
				if (b - a <= 2) tail_single++;
			}
			snprintf(msg, sizeof(msg),
				 "%s no single-kana tail (segs=%d)",
				 names[i], nseg);
			check(nseg > 0 && tail_single < 3, msg);
			printf("%s out=%s segs=%d\n", names[i], out,
			       nseg);
			snprintf(msg, sizeof(msg),
				 "%s tail resize works", names[i]);
			check(mzcjr_resize_segment(nseg - 2, 1) > 0,
			      msg);
			mzcjr_convert(longs[i], out, sizeof(out));
			/* shrink a multi-kana segment near the
			 * tail (a 1-kana segment legitimately
			 * cannot shrink) */
			seg = -1;
			for (j = mzcjr_segment_count() - 2; j >= 0;
			     j--) {
				mzcjr_segment_range(j, &a, &b);
				if (b - a > 2) { seg = j; break; }
			}
			snprintf(msg, sizeof(msg),
				 "%s tail shrink works", names[i]);
			check(seg >= 0 &&
			      mzcjr_resize_segment(seg, -1) > 0,
			      msg);
		}
		check_convert(Y_KYOU, S_REAL1, 17257,
			      "long short sentence unchanged");
		mzcjr_quit();
	}

	/* --- error paths --- */
	{
		mzcjr_config cfg;
		memset(&cfg, 0, sizeof(cfg));
		cfg.dict_path = "NO_SUCH_FILE.DIC";
		cfg.work_buf = work_buf;
		cfg.work_size = mzcjr_work_size();
		cfg.open = cb_open; cfg.open_rw = cb_open_rw;
		cfg.seek = cb_seek; cfg.read = cb_read;
		cfg.write = cb_write; cfg.close = cb_close;
		check(mzcjr_init(&cfg) < 0, "init missing dict fails");
		cfg.dict_path = sample;
		cfg.work_size = 16;
		check(mzcjr_init(&cfg) == -11, "init small work fails");
	}

	printf(failures ? "FAILURES=%d\n" : "ALL PASS\n", failures);
	free(work_buf);
	return failures ? 1 : 0;
}
