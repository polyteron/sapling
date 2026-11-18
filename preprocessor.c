#include<stdio.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

////////////////////
// Every file the TU reads goes into tu_files with its current hash; files.hash follows the newest hash
static void inclusion_visitor(CXFile included, CXSourceLocation *stack, unsigned int depth, CXClientData data) {

	struct collector	*coll = data;
	struct sql_statements	*sql  = &coll->sql;

	char *path = cxfile_path(included);
	long file_id = file_id_for(coll, included);

	if(file_id != NONE) {
		GBytes *hash = file_current_hash(coll, file_id, path);
		gsize hash_len = 0;
		const void *hash_data = hash ? g_bytes_get_data(hash, &hash_len) : NULL;

		sqlite3_bind_int64(sql->tu_file_insert, 1, coll->tu_id);
		sqlite3_bind_int64(sql->tu_file_insert, 2, file_id);
		if(hash_data)
			sqlite3_bind_blob(sql->tu_file_insert, 3, hash_data, hash_len, SQLITE_TRANSIENT);
		else
			sqlite3_bind_null(sql->tu_file_insert, 3);
		if(sqlite3_step(sql->tu_file_insert) != SQLITE_DONE)
			fprintf(stderr, "inclusion_visitor() - cannot add '%s' to the TU: %s\n", path, sqlite3_errmsg(coll->db));
		sqlite3_reset(sql->tu_file_insert);

		if(hash_data) {
			sqlite3_bind_blob(sql->file_set_hash, 1, hash_data, hash_len, SQLITE_TRANSIENT);
			sqlite3_bind_int64(sql->file_set_hash, 2, file_id);
			sqlite3_step(sql->file_set_hash);
			sqlite3_reset(sql->file_set_hash);
		}
	}

	g_free(path);

	return;
}

////////////////////
int collect_inclusions(struct collector *coll) {

	clang_getInclusions(coll->tu, &inclusion_visitor, coll);

	return 0;
}

////////////////////
// Ranges the preprocessor skipped, from #if/#ifdef branches that weren't taken, each one once
// A range runs from its opening directive (#if, #ifdef, #else ...) through the end of the directive that closes it
// Needs the TU parsed with CXTranslationUnit_DetailedPreprocessingRecord
int collect_skipped_ranges(struct collector *coll) {

	struct sql_statements	*sql = &coll->sql;
	CXSourceRangeList	*ranges = clang_getAllSkippedRanges(coll->tu);
	int			count = 0;

	if(ranges == NULL)
		return 0;

	// A header read more than once reports its skipped ranges each time
	GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	for(unsigned int i = 0; i < ranges->count; i++) {
		struct extent	ext;
		CXFile		file;
		unsigned int	line, col, offset;

		// Native files only, unless every file's functions are collected
		clang_getExpansionLocation(clang_getRangeStart(ranges->ranges[i]), &file, &line, &col, &offset);
		if(!coll->all_functions) {
			char *path = file ? cxfile_path(file) : NULL;
			int native = path && path_is_native(coll, path);
			g_free(path);
			if(!native)
				continue;
		}

		get_extent(coll, ranges->ranges[i], &ext);

		char *key = g_strdup_printf("%ld:%u:%u:%u:%u", ext.file_id, ext.begin_line, ext.begin_col, ext.end_line, ext.end_col);
		if(!g_hash_table_add(seen, key))
			continue;
		count++;

		sqlite3_bind_int64(sql->skipped_insert, 1, coll->tu_id);
		sqlite3_bind_int64(sql->skipped_insert, 2, ext.file_id);
		sqlite3_bind_int(sql->skipped_insert, 3, ext.begin_line);
		sqlite3_bind_int(sql->skipped_insert, 4, ext.begin_col);
		sqlite3_bind_int(sql->skipped_insert, 5, ext.end_line);
		sqlite3_bind_int(sql->skipped_insert, 6, ext.end_col);
		if(sqlite3_step(sql->skipped_insert) != SQLITE_DONE)
			fprintf(stderr, "collect_skipped_ranges() - cannot add a skipped range: %s\n", sqlite3_errmsg(coll->db));
		sqlite3_reset(sql->skipped_insert);
	}

	g_hash_table_destroy(seen);
	clang_disposeSourceRangeList(ranges);

	return count;
}
