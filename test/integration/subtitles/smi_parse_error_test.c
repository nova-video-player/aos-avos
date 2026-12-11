// Copyright 2026 Courville Software
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/*
 * Check language selection and cue timing with the real SAMI parser. Empty tracks must also
 * close the file and release their metadata.
 * parse_SMI() is static, so its source is included and external dependencies are stubbed.
 *
 * Run under AddressSanitizer (Linux also gives LeakSanitizer) to catch a future return to
 * the old order: subtitle_clean_error() first, afree() afterwards.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "subtitle_format.h"
#include "sub_format.h"
#include "i18n.h"
#include "astdlib.h"

/* Same contract as Source/util.c's case-insensitive finder. */
char *strstrNC(char *string, char *tofind)
{
	size_t len = strlen(tofind);
	for (; *string; ++string) {
		if (!strncasecmp(string, tofind, len))
			return string;
	}
	return NULL;
}

int strncmpNC(const char *s1, const char *s2, int length)
{
	return strncasecmp(s1, s2, length);
}

/* Only reached for cues with legacy codepages; the fixtures use UTF-8. */
int I18N_codepage_to_unicode(const unsigned char *t, wchar *uc)
{
	(void)t;
	(void)uc;
	return 0;
}

void utf16_to_utf8(unsigned char *utf8, const unsigned short *utf16, int utf8_max)
{
	(void)utf8;
	(void)utf16;
	(void)utf8_max;
}

/* The real registry lives in subtitle_formats.c; the format's constructor calls this. */
int subtitle_register_format(SUBTITLE_REG_FORMAT *reg)
{
	(void)reg;
	return 0;
}

/* The real cleanup helper, with the identifier free outside the list walk. */
void subtitle_clean_error(uni_sub *subs)
{
	if (!subs)
		return;
	sub_line *line = subs->first;
	while (line) {
		sub_line *next = line->next;
		afree(line->top);
		afree(line->bottom);
		afree(line);
		line = next;
	}
	afree(subs->identifier);
}

/* The parser uses clean_tags=0, for which the real formatter returns a copy. */
char *subtitle_clean_formatter(char *line, int clean_tags)
{
	(void)clean_tags;
	return astrdup(line);
}

#include "../../Source/subtitle_smi.c"

static void free_header(subt_orig *subs)
{
	for (unsigned int i = 0; i < subs->lan_count; ++i) {
		sub_coding_style *style = subs->title_langs[i];
		afree(style->id);
		afree(style->name);
		afree(style->lang);
		afree(style->type);
		afree(style);
	}
	afree(subs->title_langs);
	afree(subs->default_language);
}

static int check_document(const char *header, const char *body, int expected_end)
{
	char path[] = "/tmp/avos-smi-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		perror("mkstemp");
		return 0;
	}
	FILE *file = fdopen(fd, "w");
	if (!file) {
		perror("fdopen");
		close(fd);
		remove(path);
		return 0;
	}
	fprintf(file, "<SAMI>\n<HEAD>%s</HEAD>\n<BODY>\n%s", header, body);
	fclose(file);

	subt_orig subs;
	memset(&subs, 0, sizeof(subs));
	subs.filename = path;
	uni_sub *parsed = parse_SMI(&subs, 0);
	remove(path);

	int ok = expected_end < 0 ? !parsed : parsed && parsed->last && parsed->last->end == expected_end;
	if (!ok)
		fprintf(stderr, "Unexpected final cue for header [%s], expected %d ms\n", header, expected_end);
	if (parsed) {
		subtitle_clean_error(parsed);
		afree(parsed);
	}
	free_header(&subs);
	return ok;
}

// Inspect the ASS dialogue sent to libass, after both SAMI parsing and tag conversion.
static const char *expected_text;

static int record_dialogue(SUB_FORMAT_BACKEND *be, const uint8_t *data, int size,
                           int64_t pts, int64_t duration)
{
	const char *text = strstr((const char *)data, ",0,Default,,0,0,0,,");
	if (text && !strcmp(text + strlen(",0,Default,,0,0,0,,"), expected_text)) return 0;
	fprintf(stderr, "Unexpected ASS dialogue: %.*s\n", size, data);
	return -1;
}

static int record_open(SUB_FORMAT_BACKEND *be, const SUB_FORMAT_OPEN_PARAMS *params) { return 0; }
static int record_close(SUB_FORMAT_BACKEND *be) { return 0; }

SUB_FORMAT_BACKEND *sub_format_ssa_create(void)
{
	SUB_FORMAT_BACKEND *be = calloc(1, sizeof(*be));
	be->open = record_open;
	be->feed = record_dialogue;
	be->close = record_close;
	return be;
}

extern SUB_FORMAT_BACKEND *sub_format_srt_create(void);

static int check_language(char *path, const char *language, SUB_FORMAT_BACKEND *be)
{
	subt_orig subs = {.filename = path, .default_language = astrdup(language), .utf8 = 1};
	uni_sub *parsed = parse_SMI(&subs, 0);
	sub_line *first = parsed ? parsed->first : NULL;
	sub_line *second = first ? first->next : NULL;
	int ok;
	if (!strcmp(language, "en")) {
		ok = first && first->top && first->start == 160 && first->end == 4880 &&
		     second && second->top &&
		     second->start == 2159 && second->end == 6160 && !second->next;
		if (ok) {
			expected_text = "{\\i1}It's \"ready\"{\\i0}\\N<b> &lt; 🙂";
			ok &= be->feed_sami(be, (const uint8_t *)first->top, strlen(first->top), 160, 4720) == 0;
			expected_text = "\u00a0Two\u00a0words © ' &bad &#x; &unknown; &#xD800; &#1114112; \\{\\\u2060N\\}";
			ok &= be->feed_sami(be, (const uint8_t *)second->top, strlen(second->top), 2159, 4001) == 0;
		}
	} else if (!strcmp(language, "en-US")) {
		ok = first && first->top && !strcmp(first->top, "Other track") &&
		     first->start == 100 && first->end == 900 && !second;
	} else {
		ok = parsed == NULL;  /* Declared in the header without any captions. */
	}
	printf("%s SAMI class %s\n", ok ? "ok" : "FAIL", language);
	if (parsed) {
		subtitle_clean_error(parsed);
		afree(parsed);
	}
	free_header(&subs);
	return ok;
}

static int check_paragraphs(char *path, const char *language)
{
	subt_orig subs = {.filename = path, .default_language = astrdup(language), .utf8 = 1};
	uni_sub *parsed = parse_SMI(&subs, 0);
	sub_line *shared = parsed ? parsed->first : NULL;
	sub_line *local = shared ? shared->next : NULL;
	int english = !strcmp(language, "en");
	int ok = shared && shared->start == 100 && shared->end == 1000 &&
		!strcmp(shared->top, "Everyone") && local && local->start == 1000 &&
		local->end == 2000 && !strcmp(local->top, english ? "one\\Ntwo\\Nthree\\Nfour" : "Bonjour");
	if (ok && english)
		ok = local->next && local->next->start == 4000 && local->next->end == 5000 &&
			!strcmp(local->next->top, "Last") && local->next->next &&
			local->next->next->start == 5000 && local->next->next->end == 15000 &&
			!strcmp(local->next->next->top, "Last words") && !local->next->next->next;
	else if (ok)
		ok = !local->next;
	printf("%s SAMI paragraphs %s\n", ok ? "ok" : "FAIL", language);
	subtitle_clean_error(parsed);
	afree(parsed);
	free_header(&subs);
	return ok;
}

static int check_menu(char *path, const char *second_id, const char *second_name, const char *second_lang)
{
	FILE *file = fopen(path, "r");
	if (!file) return 0;
	int count = 0;
	subt_orig subs = {0};
	subs.title_langs = info_SMI(file, &count, NULL, NULL);
	subs.lan_count = count;
	fclose(file);
	int ok = count == 2 && !strcmp(subs.title_langs[0]->id, "en") &&
		!strcmp(subs.title_langs[1]->id, second_id) &&
		!strcmp(subs.title_langs[1]->name, second_name) &&
		!strcmp(subs.title_langs[1]->lang, second_lang);
	printf("%s SAMI track menu %s\n", ok ? "ok" : "FAIL", second_id);
	free_header(&subs);
	return ok;
}

static int check_sources(char *path, const char *language, SUB_FORMAT_BACKEND *be)
{
	const char *english[] = {"Steed", "Steed\\NListen.", "Steed\\NListen. Again.", NULL,
	                         "Steed\\NFootsteps.", "Mrs Peel\\NCome in.", "Quiet.", "Radio\\NNews.", "Radio\\NWeather."};
	const char *french[] = {"La radio", "La radio\\NÉcoutez.", "La radio\\NÉcoutez. Encore.", NULL,
	                        "La radio\\NFootsteps.", NULL, NULL, "Radio\\NNews.", "Radio\\NWeather."};
	const char **expected = !strcmp(language, "en") ? english : french;
	subt_orig subs = {.filename = path, .default_language = astrdup(language), .utf8 = 1};
	uni_sub *parsed = parse_SMI(&subs, 0);
	int ok = parsed != NULL;
	// Enter each interval independently, backwards, as a seek into an already parsed track would.
	sub_line *line = parsed ? parsed->last : NULL;
	for (int i = 8; i >= 0 && ok; i--) {
		int start = (i + 1) * 1000;
		if (!expected[i]) {
			ok = !line || line->end <= start;
			continue;
		}
		expected_text = expected[i];
		ok = line && line->start == start && line->end == start + (i == 8 ? 10000 : 1000) &&
		     be->feed_sami(be, (const uint8_t *)line->top, strlen(line->top), start, line->end - start) == 0;
		if (line) line = line->prev;
	}
	ok = ok && !line;
	printf("%s SAMI source labels %s\n", ok ? "ok" : "FAIL", language);
	subtitle_clean_error(parsed);
	afree(parsed);
	free_header(&subs);
	return ok;
}

int main(int argc, char **argv)
{
	if (argc != 4) return 1;
	int ok = check_menu(argv[1], "en-US", "American English", "en-US");
	ok &= check_menu(argv[2], "fr", "French captions", "fr-FR");
	ok &= check_paragraphs(argv[2], "en");
	ok &= check_paragraphs(argv[2], "fr");
	ok &= check_document("", "", -1);
	ok &= check_document("", "</BODY>\n", -1);
	if (ok)
		printf("ok parse_SMI frees the empty record on both exits\n");
	const char *last = "<SYNC Start=1000><P>Last";
	ok &= check_document("<SAMIParam><!--\r\nTimeStamp=ms\r\nlEnGtH = \"2500\"\r\n--></SAMIParam>", last, 2500);
	ok &= check_document("<SAMIParam>Length=30000</SAMIParam>", last, 30000);
	ok &= check_document("<SAMIParam>Length=30000</SAMIParam>",
	                     "<SYNC Start=1000><P>Last<SYNC Start=2000><P>&nbsp;", 2000);
	ok &= check_document("<TITLE>Length=2500</TITLE>", last, 11000);
	ok &= check_document("<SAMIParam>Media=\"clip.avi\", \"Clip Length=2500 audio.wav\"</SAMIParam>", last, 11000);
	ok &= check_document("<SAMIParam>Length=2500 TimeStamp=Frame</SAMIParam>", last, 11000);
	ok &= check_document("<SAMIParam>Length=2500ms</SAMIParam>", last, 11000);
	ok &= check_document("<SAMIParam>Length=\"2500\"ms</SAMIParam>", last, 11000);
	ok &= check_document("<SAMIParam>Length=2147483648</SAMIParam>", last, 11000);
	ok &= check_document("<SAMIParam>Length=1000</SAMIParam>", last, 11000);
	SUB_FORMAT_BACKEND *be = sub_format_srt_create();
	SUB_FORMAT_OPEN_PARAMS params = {0};
	if (be->open(be, &params) != 0) return 1;
	ok &= check_language(argv[1], "en", be);
	ok &= check_language(argv[1], "en-US", be);
	ok &= check_language(argv[1], "el", be);
	ok &= check_sources(argv[3], "en", be);
	ok &= check_sources(argv[3], "fr", be);
	expected_text = "&quot;";
	ok &= be->feed(be, (const uint8_t *)expected_text, strlen(expected_text), 0, 1000) == 0;
	be->close(be);
	free(be);
	return ok ? 0 : 1;
}
