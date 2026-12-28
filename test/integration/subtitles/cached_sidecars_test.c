// Copyright 2026 Courville Software
// SPDX-License-Identifier: Apache-2.0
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

#include "subtitle_format.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(condition, label) do { \
	if (!(condition)) { fprintf(stderr, "FAIL %s\n", label); return 1; } \
	printf("ok %s\n", label); \
} while (0)

int main(int argc, char **argv)
{
	const char *roots[] = {"local/", "cache/", NULL};
	if (argc != 2 || chdir(argv[1])) return 1;
	subtitle_files *files = subtitle_check_files(roots, "film.mp4");
	CHECK(files && files->count == 1, "cache-only sidecar");
	subt_orig *playing = files->files;
	if (rename("local/late", "local/film.srt")) return 1;
	files = subtitle_check_files_incremental(roots, "film.mp4", files);
	CHECK(files && files->count == 1 && files->files == playing && !playing->is_new_scan,
	      "late original preserves the live cache track");
	subtitle_free_files(files);
	files = subtitle_check_files(roots, "film.mp4");
	CHECK(files && files->count == 1 && !strcmp(files->files->org_name, "local/film.srt"),
	      "fresh open prefers the local original");
	if (rename("local/different", "cache/film.srt")) return 1;
	files = subtitle_check_files_incremental(roots, "film.mp4", files);
	CHECK(files && files->count == 2, "same name and size with different text stays selectable");
	subtitle_free_files(files);

	if (rename("cache/film.srt", "cache/Film 10.srt") ||
	    rename("local/film.srt", "local/Film 1 - English.srt")) return 1;
	files = subtitle_check_files(roots, "Film 1.mkv");
	CHECK(files && files->count == 1 && !strcmp(files->files->org_name, "local/Film 1 - English.srt"),
	      "descriptive label matches but a different episode does not");
	subtitle_free_files(files);

	if (rename("local/Film 1 - English.srt", "local/Film English.srt") ||
	    rename("cache/Film 10.srt", "cache/Film[eng].srt") ||
	    link("local/Film English.srt", "local/Film 2.srt")) return 1;
	files = subtitle_check_files(roots, "Film.mkv");
	CHECK(files && files->count == 2, "space and bracket labels match without including Film 2");
	subtitle_free_files(files);

	files = subtitle_check_files(roots, "movie.mp4");
	CHECK(files && files->count == 2, "same IDX with different SUB images stays selectable");
	subtitle_free_files(files);
	if (unlink("cache/movie.sub") || link("local/movie.sub", "cache/movie.sub")) return 1;
	files = subtitle_check_files(roots, "movie.mp4");
	CHECK(files && files->count == 1, "matching IDX and SUB pair appears once");
	subtitle_free_files(files);
	return 0;
}
