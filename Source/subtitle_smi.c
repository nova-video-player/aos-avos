/*
 * Copyright 2017 Archos SA
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "global.h"
#include "debug.h"
#include "subtitle_format.h"
#include "util.h"
#include "astdlib.h"
#include "i18n.h"

#include <ctype.h>
#include <limits.h>
#include <libavutil/bprint.h>
#include <libavutil/common.h>

#define DBG if(Debug[DBG_SUB])


// Seeks to the beginning of the file, skipping a leading UTF-8 BOM
// (EF BB BF) if present. Every "start of file" seek in this parser must go
// through here rather than a raw fseek(file,0,SEEK_SET): detect_SMI,
// info_SMI, and parse_SMI each independently rewind and re-read from the
// top, and a raw seek-to-0 would re-introduce the BOM bytes into the
// header/body scan every time, breaking the "<SAMI>" match in detect_SMI
// and offsetting every subsequent line read.
static void smi_seek_start( FILE *file )
{
	fseek( file, 0, SEEK_SET );
	int c0 = fgetc( file ), c1 = fgetc( file ), c2 = fgetc( file );
	if( (unsigned char)c0 == 0xEF && (unsigned char)c1 == 0xBB && (unsigned char)c2 == 0xBF ) {
		return; // leave positioned right after the BOM
	}
	fseek( file, 0, SEEK_SET );
}

static int detect_SMI( FILE * file )
{
	//make sure that read starts at the beginning of file (skipping BOM)
	smi_seek_start( file );
	
	char _tmp[ LINE_LEN + 1 ];
	char* tmp = _tmp;
	if ( !fgets( tmp, LINE_LEN, file ) ) {
		goto ErrorExit;
	}
	if ( strstrNC( tmp, "<SAMI>" ) ) {
		smi_seek_start( file );
DBG serprintf( "SMI: found!\n" );
		return 0;
	}

ErrorExit:
DBG serprintf( "SMI: not SAMI\n" );
	return 1;
}

static uni_sub *store_title(uni_sub* sub_rec, sub_line* title)
{
	if(!title){
		return sub_rec;
	}
	if(title->top == 0 && title->bottom == 0){
		afree(title);
		return sub_rec;
	}
	if(!sub_rec->first){
		sub_rec->first = title;
		sub_rec->last  = title;
	} else {
		title->prev = sub_rec->last;
		sub_rec->last->next = title;
		sub_rec->last = title;	
	}
	return sub_rec;
}
// Read a markup token or a run of text. File newlines have no structural
// meaning. Quoted '>' and markup inside comments cannot end a tag early.
static int next_token(FILE *file, AVBPrint *token)
{
	av_bprint_clear(token);
	int c = getc_unlocked(file);
	if (c == EOF) return 0;
	if (c != '<') {
		do {
			av_bprint_chars(token, c, 1);
			c = getc_unlocked(file);
		} while (c != EOF && c != '<');
		if (c != EOF) ungetc(c, file);
		return 1;
	}
	av_bprint_chars(token, '<', 1);
	int quote = 0, comment = 0, dashes = 0;
	while ((c = getc_unlocked(file)) != EOF) {
		av_bprint_chars(token, c, 1);
		if (comment) {
			if (c == '>' && dashes == 2) break;
			dashes = c == '-' ? FFMIN(dashes + 1, 2) : 0;
		} else if (token->len == 4 && !strcmp(token->str, "<!--")) {
			comment = 1;
		} else if (quote) {
			if (c == quote) quote = 0;
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '>') {
			break;
		}
	}
	return 1;
}

static int is_tag(const char *tag, const char *name)
{
	size_t len = strlen(name);
	return tag[0] == '<' && !strncasecmp(tag + 1, name, len) &&
		(isspace((unsigned char)tag[len + 1]) || tag[len + 1] == '>' || tag[len + 1] == '/');
}

// Only called on structural tags, whose original bytes are not needed for rendering.
static char *find_attribute(char *tag, const char *key, size_t *size)
{
	char *p = tag + 1;
	if (strncasecmp(p, "class=", 6)) p += strcspn(p, " \t\r\n>");
	while (*p && *p != '>') {
		p += strspn(p, " \t\r\n/");
		char *name = p;
		p += strcspn(p, " \t\r\n=/>");
		size_t len = p - name;
		p += strspn(p, " \t\r\n");
		if (*p != '=') continue;
		p++;
		p += strspn(p, " \t\r\n");
		int quote = *p == '\'' || *p == '"' ? *p++ : 0;
		char *value = p;
		if (quote) {
			while (*p && *p != quote) p++;
		} else {
			p += strcspn(p, " \t\r\n/>");
		}
		if (len == strlen(key) && !strncasecmp(name, key, len)) {
			*size = p - value;
			return value;
		}
		if (quote && *p) p++;
	}
	return NULL;
}

static char *attribute(char *tag, const char *key)
{
	size_t size;
	char *value = find_attribute(tag, key, &size);
	if (value) value[size] = 0;
	return value;
}

static int source_id(char *tag)
{
	size_t size;
	char *id = find_attribute(tag, "id", &size);
	return id && size == 6 && !strncasecmp(id, "source", size);
}

// SAMI activates the speaker line with a #Source rule in the STYLE block.
static int defines_source(char *css)
{
	if (!strncmp(css, "<!--", 4)) css += 4;
	while (*css) {
		css += strspn(css, " \t\r\n");
		if (!strncmp(css, "/*", 2)) {
			char *end = strstr(css + 2, "*/");
			if (!end) break;
			css = end + 2;
			continue;
		}
		if (!strncasecmp(css, "#source", 7)) {
			char *after = css + 7;
			if (after[strspn(after, " \t\r\n")] == '{') return 1;
		}
		char *end = strchr(css, '}');
		if (!end) break;
		css = end + 1;
	}
	return 0;
}

static int matches_class(const char *id, const char *language)
{
	if (id && *id == '.') id++;
	return !id || !strcmp(id, language);
}

static int parse_milliseconds(const char *value)
{
	if (!value || !isdigit((unsigned char)*value)) return -1;
	char *end;
	long long ms = strtoll(value, &end, 10);
	return *end || ms > INT_MAX ? -1 : (int)ms;
}

static int sync_start(char *tag)
{
	return parse_milliseconds(attribute(tag, "start"));
}

// SAMIParam contains key=value assignments, often wrapped in an HTML comment.
// Consume whole quoted values so that, for example, a media title containing
// "Length=..." cannot supply the document duration.
static void read_timing_params(char *s, int *length, int *milliseconds)
{
	if (!strncmp(s, "<!--", 4)) {
		s += 4;
		char *end = strstr(s, "-->");
		if (!end) return;
		*end = 0;
	} else if (*s == '<') {
		return;
	}
	while (*s) {
		s += strspn(s, " \t\r\n;,");
		if (!*s) break;
		char *key = s;
		size_t n = strcspn(s, "= \t\r\n;,");
		s += n;
		s += strspn(s, " \t\r\n");
		if (*s == '=') {
			s++;
			s += strspn(s, " \t\r\n");
		} else {
			// Media may list a second quoted filename after a comma.
			n = 0;
			s = key;
		}
		char quote = (*s == '"' || *s == '\'') ? *s++ : 0;
		char *value = s;
		if (quote) {
			s = strchr(s, quote);
			if (!s) return;
			if (s[1] && !strchr(" \t\r\n;,", s[1])) {
				s += strcspn(s, " \t\r\n;,");
				continue;
			}
		} else {
			s += strcspn(s, " \t\r\n;,");
		}
		if (*s) *s++ = 0;
		if (n == 6 && !strncasecmp(key, "Length", n))
			*length = parse_milliseconds(value);
		else if (n == 9 && !strncasecmp(key, "TimeStamp", n))
			*milliseconds = !strcasecmp(value, "ms");
	}
}

static void append_text(AVBPrint *text, const char *p, int utf8)
{
	while (*p) {
		if (*p == '\r' || *p == '\n') {
			p += strspn(p, " \t\r\n");
			if (av_bprint_is_complete(text) && text->len && text->str[text->len - 1] != ' ')
				av_bprint_chars(text, ' ', 1);
		} else {
#ifdef CONFIG_I18N
			if (!utf8 && (unsigned char)*p >= 0x80) {
				wchar uc;
				int size = I18N_codepage_to_unicode((const unsigned char *)p, &uc);
				if (size > 0) {
					uint8_t byte;
					PUT_UTF8(uc, byte, av_bprint_chars(text, byte, 1););
					p += size;
					continue;
				}
			}
#endif
			av_bprint_chars(text, *p++, 1);
		}
	}
}

static char *trim(char *s)
{
	while (isspace((unsigned char)*s)) s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) end--;
	*end = 0;
	return s;
}

static int visible_paragraph(const char *text)
{
	return *text && strcasecmp(text, "&nbsp;") && strcasecmp(text, "&nbsp");
}

// CSS declarations can span lines, appear in any order and use quoted menu names.
static sub_coding_style **read_styles(char *css, int *count)
{
	sub_coding_style **styles = NULL;
	char *open;
	while ((open = strchr(css, '{'))) {
		char *end = strchr(open + 1, '}');
		if (!end) break;
		*open = *end = 0;
		char *selector = strrchr(css, '.');
		css = end + 1;
		if (!selector) continue;
		char *id = trim(selector + 1);
		if (!*id || strpbrk(id, " \t\r\n")) continue;
		char *declarations = open + 1;
		char *part, *name = NULL, *lang = NULL;
		while ((part = strsep(&declarations, ";"))) {
			char *value = strchr(part, ':');
			if (!value) continue;
			*value++ = 0;
			value = trim(value);
			size_t n = strlen(value);
			if (n >= 2 && (*value == '"' || *value == '\'') && value[n-1] == *value) {
				value[n-1] = 0;
				value++;
			}
			part = trim(part);
			if (!strcasecmp(part, "name")) name = value;
			if (!strcasecmp(part, "lang")) lang = value;
		}
		if (!lang && !name) continue;
		sub_coding_style *style = acalloc(1, sizeof(*style));
		style->id = astrdup(id);
		style->name = astrdup(name && *name ? name : id);
		style->lang = astrdup(lang ? lang : "");
		styles = arealloc(styles, (*count + 1) * sizeof(*styles));
		styles[(*count)++] = style;
	}
	return styles;
}

static sub_coding_style **info_SMI(FILE *file, int *count, uint32_t *palette, int *has_palette)
{
	*count = 0;
	smi_seek_start(file);
	AVBPrint token, header;
	av_bprint_init(&token, 256, AV_BPRINT_SIZE_UNLIMITED);
	av_bprint_init(&header, 256, AV_BPRINT_SIZE_UNLIMITED);
	while (next_token(file, &token) && !is_tag(token.str, "body")) {
		if (*token.str != '<' || !strncmp(token.str, "<!--", 4))
			av_bprintf(&header, "%s ", token.str);
	}
	sub_coding_style **styles = read_styles(header.str, count);
	av_bprint_finalize(&header, NULL);
	// A file containing only unclassified captions is one ordinary text track.
	if (!*count) {
		styles = acalloc(1, sizeof(*styles));
		styles[0] = acalloc(1, sizeof(*styles[0]));
		styles[0]->id = astrdup("");
		styles[0]->name = astrdup("SAMI");
		styles[0]->lang = astrdup("");
		*count = 1;
	}

	// Scan once for populated classes before publishing the menu. Stop as soon
	// as all are accounted for. The actual cue lists are still built by the worker.
	unsigned char *seen = acalloc(*count, 1);
	int remaining = *count, active = 0, index = -1;
	while (remaining && next_token(file, &token)) {
		char *s = token.str;
		if (is_tag(s, "/body") || is_tag(s, "/sami")) break;
		if (is_tag(s, "sync")) {
			active = sync_start(s) >= 0;
			index = -1; // unclassified text applies to every track
		} else if (is_tag(s, "p") || !strncasecmp(s, "<class=", 7)) {
			char *id = attribute(s, "class");
			index = -1;
			if (id) {
				for (index = 0; index < *count; index++)
					if (matches_class(id, styles[index]->id)) break;
			}
		} else if (is_tag(s, "/p") || is_tag(s, "/sync")) {
			index = *count;
		} else if (active && index < *count && *s != '<' && visible_paragraph(trim(s))) {
			if (index < 0) {
				memset(seen, 1, *count);
				break;
			}
			if (!seen[index]) {
				seen[index] = 1;
				remaining--;
			}
		}
	}
	av_bprint_finalize(&token, NULL);
	int n = 0;
	for (int i = 0; i < *count; i++) {
		if (seen[i]) {
			styles[n++] = styles[i];
		} else {
			afree(styles[i]->id);
			afree(styles[i]->name);
			afree(styles[i]->lang);
			afree(styles[i]);
		}
	}
	afree(seen);
	*count = n;
	if (!n) {
		afree(styles);
		return NULL;
	}
	return styles;
}

// Each language is parsed separately. The source survives a SYNC, while
// dialogue and an explicit source update belong to one timed interval.
struct smi_caption {
	AVBPrint dialogue;
	AVBPrint source;
	int in_source;
	int source_changed;
	const char *previous_dialogue;
};

static void finish_paragraph(AVBPrint *paragraph, struct smi_caption *caption)
{
	AVBPrint *target = caption->in_source ? &caption->source : &caption->dialogue;
	char *s = trim(paragraph->str);
	if (caption->in_source) {
		av_bprint_clear(target);
		caption->source_changed = 1;
		caption->in_source = 0;
	}
	if (visible_paragraph(s)) {
		if (target->len) av_bprintf(target, "\\N");
		av_bprintf(target, "%s", s);
	}
	av_bprint_clear(paragraph);
}

static int finish_cue(uni_sub *out, struct smi_caption *caption, int start, int end)
{
	AVBPrint *cue = &caption->dialogue, *source = &caption->source;
	if (!av_bprint_is_complete(cue) || !av_bprint_is_complete(source)) return 0;
	if (start >= 0 && (cue->len || (caption->source_changed && source->len))) {
		int separator = source->len && cue->len ? 2 : 0;
		size_t prefix = (size_t)source->len + separator;
		if (prefix + cue->len >= cue->size_max) return 0;
		sub_line *line = acalloc(1, sizeof(*line));
		if (!line) return 0;
		line->top = amalloc(prefix + cue->len + 1);
		if (!line->top) {
			afree(line);
			return 0;
		}
		line->start = start;
		// A cue is terminated by the next authored SYNC, even in files
		// where a subsequent cue starts before this one has cleared.
		line->end = end >= 0 ? end : (int)FFMIN((int64_t)start + 10000, INT_MAX);
		memcpy(line->top, source->str, source->len);
		if (separator) memcpy(line->top + source->len, "\\N", separator);
		memcpy(line->top + prefix, cue->str, cue->len + 1);
		// Continuations append to dialogue alone, even if the speaker changes.
		caption->previous_dialogue = line->top + prefix;
		store_title(out, line);
	}
	av_bprint_clear(cue);
	caption->source_changed = 0;
	return 1;
}

static uni_sub *parse_SMI(subt_orig *subs, int clean_tags)
{
	FILE *file = subs->filename ? fopen(subs->filename, "r") : NULL;
	if (!file) return NULL;
	const char *language = subs->default_language;
	if (!language) {
		if (!subs->title_langs) {
			int count = 0;
			subs->title_langs = info_SMI(file, &count, NULL, NULL);
			subs->lan_count = count;
		}
		if (subs->lan_count && subs->title_langs)
			language = subs->default_language = astrdup(subs->title_langs[0]->id);
	}
	if (!language) {
		fclose(file);
		return NULL;
	}

	uni_sub *out = acalloc(1, sizeof(*out));
	AVBPrint token, paragraph;
	struct smi_caption caption = {0};
	av_bprint_init(&token, 256, AV_BPRINT_SIZE_UNLIMITED);
	av_bprint_init(&paragraph, 256, AV_BPRINT_SIZE_UNLIMITED);
	// The text backend reserves six bytes per input byte plus its ASS prefix.
	av_bprint_init(&caption.dialogue, 256, (INT_MAX - 160) / 6);
	av_bprint_init(&caption.source, 128, caption.dialogue.size_max);
	smi_seek_start(file);
	int body = 0, start = -1, selected = 0;
	int in_params = 0, length = -1, milliseconds = 1;
	int in_style = 0, has_source = 0, ok = 1;
	while (next_token(file, &token) && av_bprint_is_complete(&token)) {
		char *s = token.str;
		if (!body) {
			body = is_tag(s, "body");
			if (is_tag(s, "samiparam")) in_params = 1;
			else if (is_tag(s, "/samiparam")) in_params = 0;
			else if (in_params) read_timing_params(s, &length, &milliseconds);
			else if (is_tag(s, "style")) in_style = 1;
			else if (is_tag(s, "/style")) in_style = 0;
			else if (in_style && !has_source) has_source = defines_source(s);
		} else if (is_tag(s, "/body") || is_tag(s, "/sami")) {
			break;
		} else if (is_tag(s, "sync")) {
			int next = sync_start(s);
			finish_paragraph(&paragraph, &caption);
			ok = finish_cue(out, &caption, start, next);
			if (!ok) break;
			start = next;
			selected = start >= 0;
		} else if (is_tag(s, "p")) {
			finish_paragraph(&paragraph, &caption);
			int speaker = has_source && source_id(s);
			char *id = attribute(s, "class");
			selected = start >= 0 && matches_class(id, language);
			caption.in_source = selected && speaker;
		} else if (!strncasecmp(s, "<class=", 7)) {
			// A continuation updates the visible paragraph at this timestamp.
			// Keep its earlier interval intact for seeks before the update.
			if (caption.in_source) finish_paragraph(&paragraph, &caption);
			selected = start >= 0 && matches_class(attribute(s, "class"), language);
			if (selected && caption.previous_dialogue && out->last->end == start)
				av_bprintf(&paragraph, "%s", caption.previous_dialogue);
		} else if (is_tag(s, "/p") || is_tag(s, "/sync")) {
			finish_paragraph(&paragraph, &caption);
			selected = 0;
		} else if (selected && is_tag(s, "br")) {
			av_bprintf(&paragraph, "\\N");
		} else if (selected && strncmp(s, "<!", 2) && !(caption.in_source && is_tag(s, "img"))) {
			append_text(&paragraph, s, subs->utf8);
		}
		if (!av_bprint_is_complete(&paragraph) || !av_bprint_is_complete(&caption.dialogue) ||
		    !av_bprint_is_complete(&caption.source)) break;
	}
	ok = ok && !ferror(file) && av_bprint_is_complete(&token) &&
		av_bprint_is_complete(&paragraph) && av_bprint_is_complete(&caption.dialogue) && av_bprint_is_complete(&caption.source);
	if (ok) {
		finish_paragraph(&paragraph, &caption);
		// Length is an absolute end time in TimeStamp units (milliseconds by default).
		ok = finish_cue(out, &caption, start, milliseconds && length > start ? length : -1);
	}
	av_bprint_finalize(&token, NULL);
	av_bprint_finalize(&paragraph, NULL);
	av_bprint_finalize(&caption.dialogue, NULL);
	av_bprint_finalize(&caption.source, NULL);
	fclose(file);
	if (ok && out->first) return out;
	subtitle_clean_error(out);
	afree(out);
	return NULL;
}

static struct SUBTITLE_FORMAT SMI = {
	"SAMI",
	detect_SMI,
	info_SMI,
	parse_SMI,
};

SUBTITLE_REGISTER_FORMAT( SMI );
