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

static sub_coding_style *chop_line( char * );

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
char* compressCoding(char* dst, char** lines, int pos, int max)
{
	int ipos = 0;
	while(pos < max && !strstr(lines[pos], "</style>") ){
		if((strlen(dst) + strlen(lines[pos])) >= LINE_LEN){
			return 0;
		}
		int i = 0;
		while(i < (strlen(lines[pos])-1)){
			if(!isspace(lines[pos][i])){
				dst[ipos++] = lines[pos][i];
				if(dst[ipos-1] == '}'){
					if(dst[0] != '.'){
						return 0;
					}
					return dst;
				}
			}
			++i;
		}
		pos++;
	}
	if(dst[0] != '.'){
		return 0;
	}

	return dst;
}
/************
 * 
 * function to parse complex SMI headers
 * 
 * ************/
static sub_coding_style **info_SMI( FILE * file, int *cnt, uint32_t *palette, int *has_palette )
{
	char _header[LINE_LEN+1];
	char* header = _header;
	int init_header_len = 30;
	int i = 0;
	char **hd = acalloc( init_header_len, sizeof(char*) );
	char *tmp;
	int styles = 0;
	sub_coding_style **style_arr = NULL;
	sub_coding_style *ifstyle = NULL;
	//make sure that reading start from the begining of file (skipping BOM)
	smi_seek_start( file );
	
	//store header to read it easier.
	header = fgets( header, LINE_LEN, file );
	while ( !strstrNC( header, "</Head>" ) ) {
		//if the header is long
		if ( i == init_header_len ) {
			hd = arealloc( hd, ( init_header_len + 10 ) * sizeof(char*) );
			init_header_len += 10;
		}
		header = ( fgets( header, LINE_LEN, file ) );
		if ( feof( file ) ) {
			DBG serprintf( "SMI: <subtitle_parse_samiheader()>: Unexpected end of file\n" );
			goto ERROR_CLEAN;
		}
		hd[i] = acalloc( LINE_LEN + 1, 1 );
		strcpy( hd[i], header );
		++i;
	}
	init_header_len = i;
	//find '-->' which come right after .XXX definitions
	for ( i = 0; i < init_header_len - 1 ; ++i ) {
		tmp = hd[i];
		if(!tmp){
			continue;
		}
		tmp = strchr(tmp, '.');
		if(!tmp){
			continue;
		}
		if(strchr(tmp, '{') && strchr(tmp,'}')){
			ifstyle = chop_line(tmp);
		} else {
			char toComp[LINE_LEN];
			memset(toComp,0,LINE_LEN);
			if(compressCoding(toComp, hd, i, init_header_len)){
				ifstyle = chop_line(toComp);
			}
		}
		   
		if(ifstyle){
			style_arr = arealloc(style_arr,(styles + 1) * sizeof(sub_coding_style*));
			style_arr[styles++] = ifstyle;
			ifstyle = 0;
		}
	}
	*cnt = styles;
	for ( i = 0; i < init_header_len; ++i ) {
		if ( hd[i] ) {
			afree( hd[i] );
		}
	}
	afree( hd );
	return style_arr;
ERROR_CLEAN:
	if(hd){
		for ( i = 0; i < init_header_len; ++i ) {
			if ( hd[i] ) {
				afree( hd[i] );
			}
		}
		afree( hd );
	}
	if(style_arr){
		for(i = 0; i < styles;++i){
			if(style_arr[i]->id)
				afree(style_arr[i]->id);
			if(style_arr[i]->name)
				afree(style_arr[i]->name);
			if(style_arr[i]->lang)
				afree(style_arr[i]->lang);
			afree(style_arr[i]);
		}
		afree(style_arr);
	}
	*cnt = 0;
	return 0;
}

/**********
 * SMI header parsing function
 * 
 * **************/
static sub_coding_style *chop_line( char *line )
{
	if(!line){
		return 0;
	}
	char *tmp = strchr( line, '{' );
	if(!tmp){
		return 0;
	}
	sub_coding_style *codex = acalloc(1, sizeof( sub_coding_style ) );
	codex->id = acalloc( tmp - line, 1);
	*tmp = '\0';
	tmp++;
	//copy the language identifier but skip the starting '.'
	line++;
	int i = 0;
	while(tmp > line){
		if(!isspace(*line))
			codex->id[i++] = *line;
		line++;
	
	}
	if(!tmp){
		return 0;
	}

	line = strchr( tmp, ':' );
	if(!line){
		return 0;
	}
	tmp = strchr( line, ';' );
	if ( !line || !tmp ) {
		DBG serprintf( "Parse error in SAMI header .XXX section\n" );
		afree(codex->id);
		afree(codex);
		return 0;
	}
	
	codex->name = acalloc( tmp - line, 1 );
	*tmp = '\0';
	//copy language name
	strcpy( codex->name, line + 1 );
	tmp++;
	line = strchr( tmp, ':' );
	tmp = strchr( line, ';' );
	if ( !line || !tmp ) {

		DBG serprintf( "Parse error in SAMI header .XXX section\n" );
		afree(codex->id);
		afree(codex->name);
		afree(codex);
		return 0;
	}
	codex->lang = acalloc( tmp - line, 1 );
	codex->type = 0;	//future use
	*tmp = '\0';
	strcpy( codex->lang, line + 1 );
	DBG serprintf( "data: '%s' '%s' '%s'\n", codex->id, codex->name, codex->lang );
	return codex;
}

/****************
 * set_SMI_code 
 * input: subt_orig* which contains data gathered this far. will be gathere if not found from struct
 * output: char* which contains the valid identifier  or NULL if not found
 * 
 * In the SMI file header .XYZ line defines languages and codepages.
 * This XYZ is later used to define different language subtitles. There may be multiple .XYZ definitions
 * 
 * Function sets the default XYZ identifies to subs->default_language. If it already exists
 * the function checks that it is valid
 * 
 * *****************/
static char *set_SMI_code( subt_orig * subs, FILE * file )
{
	int i;
	//Find out which ID codes to use. SMI format has at least one language defined, but
	//may have many. The required data can be acquired from header.
	if ( !subs->default_language ) {
		if ( !subs->title_langs ) {
			subs->title_langs = info_SMI( file, &subs->lan_count, NULL, NULL );
			if ( !subs->title_langs ) {

				DBG serprintf( "Subtitle: parseSMI: Invalid language select\n" );
				return 0;
			}
		}
		subs->default_language = astrdup( subs->title_langs[0]->id );
	}
	if ( !subs->title_langs ) {
		subs->title_langs = info_SMI( file, &subs->lan_count, NULL, NULL );
		if ( !subs->title_langs ) {
			DBG serprintf( "subtitle: parseSMI: SMI header reading error\n" );
			return 0;
		}
	}
	//verify that selected language is really found. Otherwise we wont get anything. Fall to first one
	//if the requested ID is not found
	for ( i = 0; i < subs->lan_count; ++i ) {
		if ( !strcmp( subs->default_language, subs->title_langs[i]->id ) ) {
			//found match. Use it
	//		subs->default_language = astrdup( subs->title_langs[i]->id );
			return subs->default_language;
		}
	}
	//Nope. The requested ID does not exist. Copy it from first location.
	afree( subs->default_language );
	subs->default_language = astrdup( subs->title_langs[0]->id );

	return subs->default_language;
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
static char *attribute(char *tag, const char *key)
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
			*p = 0;
			return value;
		}
		if (quote && *p) p++;
	}
	return NULL;
}

static int matches_class(const char *id, const char *language)
{
	if (id && *id == '.') id++;
	return !id || !strcmp(id, language);
}

static int sync_start(char *tag)
{
	char *value = attribute(tag, "start");
	if (!value || !isdigit((unsigned char)*value)) return -1;
	char *end;
	long long ms = strtoll(value, &end, 10);
	return *end || ms > INT_MAX ? -1 : (int)ms;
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

static void finish_paragraph(AVBPrint *paragraph, AVBPrint *cue)
{
	char *s = trim(paragraph->str);
	if (visible_paragraph(s)) {
		if (cue->len) av_bprintf(cue, "\\N");
		av_bprintf(cue, "%s", s);
	}
	av_bprint_clear(paragraph);
}

static void finish_cue(uni_sub *out, AVBPrint *cue, int start, int end)
{
	if (start >= 0 && cue->len) {
		sub_line *line = acalloc(1, sizeof(*line));
		line->start = start;
		// A cue is terminated by the next authored SYNC, even in files
		// where a subsequent cue starts before this one has cleared.
		line->end = end >= 0 ? end : (int)FFMIN((int64_t)start + 10000, INT_MAX);
		line->top = astrdup(cue->str);
		store_title(out, line);
	}
	av_bprint_clear(cue);
}

static uni_sub *parse_SMI(subt_orig *subs, int clean_tags)
{
	FILE *file = subs->filename ? fopen(subs->filename, "r") : NULL;
	if (!file) return NULL;
	const char *language = subs->default_language;
	if (!language) language = set_SMI_code(subs, file);
	if (!language) {
		fclose(file);
		return NULL;
	}

	uni_sub *out = acalloc(1, sizeof(*out));
	AVBPrint token, paragraph, cue;
	av_bprint_init(&token, 256, AV_BPRINT_SIZE_UNLIMITED);
	av_bprint_init(&paragraph, 256, AV_BPRINT_SIZE_UNLIMITED);
	// The text backend reserves six bytes per input byte plus its ASS prefix.
	av_bprint_init(&cue, 256, (INT_MAX - 160) / 6);
	smi_seek_start(file);
	int body = 0, start = -1, selected = 0;
	while (next_token(file, &token) && av_bprint_is_complete(&token)) {
		char *s = token.str;
		if (!body) {
			body = is_tag(s, "body");
		} else if (is_tag(s, "/body") || is_tag(s, "/sami")) {
			break;
		} else if (is_tag(s, "sync")) {
			int next = sync_start(s);
			finish_paragraph(&paragraph, &cue);
			finish_cue(out, &cue, start, next);
			start = next;
			selected = start >= 0;
		} else if (is_tag(s, "p")) {
			finish_paragraph(&paragraph, &cue);
			char *id = attribute(s, "class");
			selected = start >= 0 && matches_class(id, language);
		} else if (!strncasecmp(s, "<class=", 7)) {
			// A continuation updates the visible paragraph at this timestamp.
			// Keep its earlier interval intact for seeks before the update.
			selected = start >= 0 && matches_class(attribute(s, "class"), language);
			if (selected && out->last && out->last->end == start)
				av_bprintf(&paragraph, "%s", out->last->top);
		} else if (is_tag(s, "/p") || is_tag(s, "/sync")) {
			finish_paragraph(&paragraph, &cue);
			selected = 0;
		} else if (selected && is_tag(s, "br")) {
			av_bprintf(&paragraph, "\\N");
		} else if (selected && strncmp(s, "<!", 2)) {
			append_text(&paragraph, s, subs->utf8);
		}
		if (!av_bprint_is_complete(&paragraph) || !av_bprint_is_complete(&cue)) break;
	}
	int ok = !ferror(file) && av_bprint_is_complete(&token) &&
		av_bprint_is_complete(&paragraph) && av_bprint_is_complete(&cue);
	if (ok) {
		finish_paragraph(&paragraph, &cue);
		finish_cue(out, &cue, start, -1);
	}
	av_bprint_finalize(&token, NULL);
	av_bprint_finalize(&paragraph, NULL);
	av_bprint_finalize(&cue, NULL);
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
