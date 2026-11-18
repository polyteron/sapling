#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

// e_file_origin
enum file_origin {
	FO_none		= 0,
	FO_native	= 1,
	FO_compiler	= 2,
	FO_system	= 3,
	FO_extern	= 4
};

////////////////////
// Resolved path of a CXFile, g_free() it
char * cxfile_path(CXFile file) {

	CXString	cxpath = clang_File_tryGetRealPathName(file);
	const char	*path  = clang_getCString(cxpath);
	char		*resolved;

	if(path == NULL || !*path) {
		clang_disposeString(cxpath);
		cxpath = clang_getFileName(file);
		path = clang_getCString(cxpath);
	}

	char *real = path ? realpath(path, NULL) : NULL;
	if(real) {
		resolved = g_strdup(real);
		free(real);
	}
	else {
		resolved = g_strdup(path ? path : "");
	}

	clang_disposeString(cxpath);

	return resolved;
}

////////////////////
// Under the project root
int path_is_native(struct collector *coll, const char *path) {

	size_t root_len = strlen(coll->root);

	return !strncmp(path, coll->root, root_len) && (path[root_len] == '/' || coll->root[root_len - 1] == '/');
}

////////////////////
// Origin of a file:
//	native		under the project root
//	compiler	the compiler's own headers (lib/clang, lib/gcc)
//	system		clang treats it as a system header
//	extern		anything else
static enum file_origin file_origin(struct collector *coll, CXFile file, const char *path) {

	if(path_is_native(coll, path))
		return FO_native;

	if(strstr(path, "/lib/clang/") || strstr(path, "/lib/gcc/"))
		return FO_compiler;

	if(file && clang_Location_isInSystemHeader(clang_getLocationForOffset(coll->tu, file, 0)))
		return FO_system;

	return FO_extern;
}

////////////////////
// SHA1 of a file's contents, NULL if it can't be read
static GBytes * hash_file(const char *path) {

	gchar	*contents;
	gsize	length;

	if(!g_file_get_contents(path, &contents, &length, NULL))
		return NULL;

	GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA1);
	g_checksum_update(checksum, (const guchar *) contents, length);

	guint8	digest[20];
	gsize	digest_len = sizeof(digest);
	g_checksum_get_digest(checksum, digest, &digest_len);

	g_checksum_free(checksum);
	g_free(contents);

	return g_bytes_new(digest, digest_len);
}

////////////////////
// Current hash of a file, hashed once per run
GBytes * file_current_hash(struct collector *coll, long file_id, const char *path) {

	GBytes *hash = g_hash_table_lookup(coll->file_hashes, GINT_TO_POINTER(file_id));

	if(hash == NULL && file_id != 0) {
		hash = hash_file(path);
		if(hash)
			g_hash_table_insert(coll->file_hashes, GINT_TO_POINTER(file_id), hash);
	}

	return hash;
}

////////////////////
// File id for a path, the row is added when it is new
// file may be NULL when the path doesn't come from the current TU (origin is then decided by path only)
static long file_id_lookup(struct collector *coll, CXFile file, const char *path) {

	gpointer value;
	if(g_hash_table_lookup_extended(coll->file_ids, path, NULL, &value))
		return GPOINTER_TO_INT(value);

	struct sql_statements *sql = &coll->sql;
	long id = NONE;

	sqlite3_bind_text(sql->file_find, 1, path, -1, SQLITE_TRANSIENT);
	if(sqlite3_step(sql->file_find) == SQLITE_ROW)
		id = sqlite3_column_int64(sql->file_find, 0);
	sqlite3_reset(sql->file_find);

	if(id == NONE) {
		sqlite3_bind_int(sql->file_insert, 1, file_origin(coll, file, path));
		sqlite3_bind_text(sql->file_insert, 2, path, -1, SQLITE_TRANSIENT);
		if(sqlite3_step(sql->file_insert) != SQLITE_DONE) {
			fprintf(stderr, "file_id_lookup() - cannot add file '%s': %s\n", path, sqlite3_errmsg(coll->db));
		}
		else {
			id = sqlite3_last_insert_rowid(coll->db);
		}
		sqlite3_reset(sql->file_insert);
	}

	if(id != NONE)
		g_hash_table_insert(coll->file_ids, g_strdup(path), GINT_TO_POINTER(id));

	return id;
}

////////////////////
long file_id_for(struct collector *coll, CXFile file) {

	if(file == NULL)
		return 0;

	char *path = cxfile_path(file);
	long id = file_id_lookup(coll, file, path);
	g_free(path);

	return id;
}

////////////////////
long file_id_for_path(struct collector *coll, const char *path) {

	return file_id_lookup(coll, NULL, path);
}
