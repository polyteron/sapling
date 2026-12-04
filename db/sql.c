#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<sys/types.h>
#include<sys/stat.h>
#include<errno.h>
#include<sqlite3.h>
#include<glib.h>

#include "sapling.h"
#include "schema.h"

static int prepare(sqlite3 *, sqlite3_stmt **, const char *);
static int step_done(sqlite3 *, sqlite3_stmt *, const char *);
static int sql_check_version(sqlite3 *, const char *);		// [Claude]

/////////////////////////////////
int sql_exec(sqlite3 *db, const char *text) {

	char *errmsg = NULL;
	int result = sqlite3_exec(db, text, NULL, NULL, &errmsg);

	if(result != SQLITE_OK) {
		fprintf(stderr, "sql_exec() - %s\n", errmsg ? errmsg : sqlite3_errmsg(db));
		sqlite3_free(errmsg);
	}

	return result;
}

/////////////////////////////////
// Tables from db/sapling.sql, built into schema.h
static int sql_mk_tables(sqlite3 *db) {

	char *text = g_strndup((const char *) sapling_sql, sapling_sql_len);
	int result = sql_exec(db, text);
	g_free(text);

	return result;
}

/////////////////////////////////
// Open the database, creating its tables when the file is new
int sql_db_open(sqlite3 **db, const char *filename) {

	struct stat	filestat;
	int		need_tables;
	int		result;

	result = stat(filename,&filestat);

	if(result) {
		if(errno == ENOENT) {
			need_tables = 1;
		}
		else {
			fprintf(stderr, "sql_db_open() - error searching for file '%s': %m\n",filename);
			return result;
		}
	}
	else {
		need_tables = 0;
	}

	if((result = sqlite3_open(filename,db)) != SQLITE_OK) {
		fprintf(stderr, "sql_db_open() - cannot open database: %s\n",sqlite3_errmsg(*db));
		sqlite3_close(*db);
		*db = NULL;

		return result;
	}

	sql_exec(*db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;");

	if(need_tables) {
		result = sql_mk_tables(*db);

		// [Claude] a new database records the schema version it was made with
		if(result == SQLITE_OK)
			result = sql_exec(*db, "INSERT INTO \"meta\" (key, value) VALUES ('schema_version', '" SCHEMA_VERSION "');");
	}
	else {
		// [Claude] an existing database must carry this schema version
		result = sql_check_version(*db, filename);
	}

	if(result != SQLITE_OK) {
		sqlite3_close(*db);
		*db = NULL;
	}

	return result;
}

/////////////////////////////////
// [Claude] SQLITE_OK when meta.schema_version is SCHEMA_VERSION; a database without the row (or the meta table)
// predates versioning and fails
static int sql_check_version(sqlite3 *db, const char *filename) {

	sqlite3_stmt	*stmt;
	int		result = SQLITE_ERROR;

	if(sqlite3_prepare_v2(db, "SELECT value FROM \"meta\" WHERE key = 'schema_version';", -1, &stmt, NULL) != SQLITE_OK) {
		fprintf(stderr, "sql_check_version() - '%s' has no schema version: %s\n", filename, sqlite3_errmsg(db));
		return result;
	}

	if(sqlite3_step(stmt) == SQLITE_ROW) {
		const char *version = (const char *) sqlite3_column_text(stmt, 0);

		if(version && strcmp(version, SCHEMA_VERSION) == 0)
			result = SQLITE_OK;
		else
			fprintf(stderr, "sql_check_version() - '%s' has schema version %s, this collector writes %s\n",
				filename, version ? version : "(null)", SCHEMA_VERSION);
	}
	else {
		fprintf(stderr, "sql_check_version() - '%s' has no schema version\n", filename);
	}

	sqlite3_finalize(stmt);

	return result;
}

/////////////////////////////////
static int prepare(sqlite3 *db, sqlite3_stmt **stmt, const char *text) {

	int result = sqlite3_prepare_v2(db, text, -1, stmt, NULL);

	if(result != SQLITE_OK)
		fprintf(stderr, "sql_prepare() - cannot prepare '%s': %s\n", text, sqlite3_errmsg(db));

	return result;
}

/////////////////////////////////
int sql_prepare(sqlite3 *db, struct sql_statements *sql) {

	int result = SQLITE_OK;

	result |= prepare(db, &sql->file_find,
		"SELECT id FROM \"files\" WHERE name = ?;");
	result |= prepare(db, &sql->file_insert,
		"INSERT INTO \"files\" (e_origin_id, name) VALUES (?,?);");
	result |= prepare(db, &sql->file_set_hash,
		"UPDATE \"files\" SET hash = ?1, version = version + 1 WHERE id = ?2 AND (hash IS NULL OR hash != ?1);");
	result |= prepare(db, &sql->file_version,
		"SELECT version FROM \"files\" WHERE id = ?;");
	result |= prepare(db, &sql->tu_find,
		"SELECT id, args_hash FROM \"translation_units\" WHERE file_id = ?;");
	result |= prepare(db, &sql->tu_insert,
		"INSERT INTO \"translation_units\" (file_id, args_hash) VALUES (?,?);");
	result |= prepare(db, &sql->tu_files_find,
		"SELECT f.id, f.name, f.hash, f.version, t.version FROM \"tu_files\" t JOIN \"files\" f ON f.id = t.file_id "
		"WHERE t.tu_id = ?;");
	result |= prepare(db, &sql->tu_file_insert,
		"INSERT OR REPLACE INTO \"tu_files\" (tu_id, file_id, version) VALUES (?,?,?);");
	result |= prepare(db, &sql->skipped_insert,
		"INSERT INTO \"skipped_ranges\" (tu_id, file_id, begin_line, begin_col, end_line, end_col) VALUES (?,?,?,?,?,?);");
	result |= prepare(db, &sql->node_insert,
		"INSERT INTO \"trees\" (id, e_node_kind, op_a, op_b, op_c, bound_right, depth, "
		"file_id, begin_line, begin_col, end_line, end_col, flags) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?);");
	result |= prepare(db, &sql->function_insert,
		"INSERT INTO \"functions\" (tu_id, symbol_id, tree_id, file_id, begin_line, begin_col, end_line, end_col) "
		"VALUES (?,?,?,?,?,?,?,?);");
	result |= prepare(db, &sql->function_find,
		"SELECT f.id FROM \"functions\" f JOIN \"symbols\" s ON s.id = f.symbol_id WHERE s.usr = ? AND f.file_id = ?;");
	result |= prepare(db, &sql->symbol_find,
		"SELECT id FROM \"symbols\" WHERE usr = ?;");
	result |= prepare(db, &sql->symbol_insert,
		"INSERT INTO \"symbols\" (e_symbol_kind, usr, name) VALUES (?,?,?);");
	result |= prepare(db, &sql->tu_function_insert,
		"INSERT OR IGNORE INTO \"tu_functions\" (tu_id, function_id) VALUES (?,?);");
	result |= prepare(db, &sql->function_set_blocks,
		"UPDATE \"functions\" SET entry_block_id = ?, exit_block_id = ? WHERE id = ?;");
	result |= prepare(db, &sql->block_insert,
		"INSERT INTO \"basic_blocks\" (function_id, e_block_kind, branch_depth, loop_depth, first_node_id, last_node_id) "
		"VALUES (?,?,?,?,?,?);");
	result |= prepare(db, &sql->edge_insert,
		"INSERT OR IGNORE INTO \"cfg_edges\" (function_id, flags, origin_id, dest_id) VALUES (?,?,?,?);");
	result |= prepare(db, &sql->call_insert,
		"INSERT INTO \"calls\" (node_id, caller_id, callee_id) VALUES (?,?,?);");
	// [Claude] SRG
	result |= prepare(db, &sql->occurrence_insert,
		"INSERT OR IGNORE INTO \"sym_locations\" (symbol_id, file_id, line, col) VALUES (?,?,?,?);");
	result |= prepare(db, &sql->occurrence_find,
		"SELECT id FROM \"sym_locations\" WHERE file_id = ? AND line = ? AND col = ? AND symbol_id = ?;");
	result |= prepare(db, &sql->srg_edge_insert,
		"INSERT OR IGNORE INTO \"srg_edges\" (occ_a_id, occ_b_id, reltype_id) VALUES (?,?,?);");

	return result;
}

/////////////////////////////////
void sql_finalize(struct sql_statements *sql) {

	sqlite3_stmt **stmts = (sqlite3_stmt **) sql;

	for(size_t i = 0; i < sizeof(*sql) / sizeof(sqlite3_stmt *); i++)
		sqlite3_finalize(stmts[i]);

	return;
}

/////////////////////////////////
// First free trees.id: nested set ids run across the whole database
long sql_next_node_id(sqlite3 *db) {

	sqlite3_stmt	*stmt;
	long		next = 1;

	if(prepare(db, &stmt, "SELECT COALESCE(MAX(bound_right), 0) + 1 FROM \"trees\";") != SQLITE_OK)
		return next;

	if(sqlite3_step(stmt) == SQLITE_ROW)
		next = sqlite3_column_int64(stmt, 0);
	sqlite3_finalize(stmt);

	return next;
}

/////////////////////////////////
static int blob_equal(const void *a, int a_len, GBytes *b) {

	gsize b_len = 0;
	const void *b_data = b ? g_bytes_get_data(b, &b_len) : NULL;

	if(a == NULL || b_data == NULL)
		return a == NULL && b_data == NULL;

	return (gsize) a_len == b_len && !memcmp(a, b_data, b_len);
}

/////////////////////////////////
// Whether a TU is collected and up to date: same arguments, and every file it read unchanged: no change
// recorded since the TU was collected (version), and none since the last one recorded (hash)
// Returns 1 when current; *tu_id is the existing TU's id, NONE when it isn't collected
int sql_tu_is_current(struct collector *coll, long file_id, GBytes *args_hash, long *tu_id) {

	struct sql_statements	*sql = &coll->sql;
	int			current = 0;

	*tu_id = NONE;

	sqlite3_bind_int64(sql->tu_find, 1, file_id);
	if(sqlite3_step(sql->tu_find) == SQLITE_ROW) {
		*tu_id = sqlite3_column_int64(sql->tu_find, 0);
		current = blob_equal(sqlite3_column_blob(sql->tu_find, 1), sqlite3_column_bytes(sql->tu_find, 1), args_hash);
	}
	sqlite3_reset(sql->tu_find);

	if(!current)
		return 0;

	sqlite3_bind_int64(sql->tu_files_find, 1, *tu_id);
	while(current && sqlite3_step(sql->tu_files_find) == SQLITE_ROW) {
		long		id      = sqlite3_column_int64(sql->tu_files_find, 0);
		const char	*name   = (const char *) sqlite3_column_text(sql->tu_files_find, 1);
		long		version = sqlite3_column_int64(sql->tu_files_find, 3);
		long		seen    = sqlite3_column_int64(sql->tu_files_find, 4);
		GBytes		*now    = file_current_hash(coll, id, name);

		current = seen == version &&
			  blob_equal(sqlite3_column_blob(sql->tu_files_find, 2), sqlite3_column_bytes(sql->tu_files_find, 2), now);
	}
	sqlite3_reset(sql->tu_files_find);

	return current;
}

/////////////////////////////////
// A definition another TU still defines, handed to that TU
struct moved_function {
	long	id;
	long	file_id;
	long	tu_id;
};

/////////////////////////////////
// A definition no TU defines any more, with the range of its tree
struct dead_function {
	long	tree_id;
	long	bound_right;
	// [Claude] the function's extent: its occurrences are the ones inside it
	long		file_id;
	unsigned int	begin_line, begin_col;
	unsigned int	end_line, end_col;
};

/////////////////////////////////
// Remove a TU: it no longer defines anything; a definition it collected that other TUs still define is
// handed to one of them along with the TU's skipped ranges for its file, and the rest of its definitions go
// with their trees, blocks, edges and calls
int sql_delete_tu(sqlite3 *db, long tu_id) {

	sqlite3_stmt	*kept = NULL, *move_function = NULL, *move_skipped = NULL, *dead = NULL, *drop_tree = NULL;
	sqlite3_stmt	*drop_srg_edges = NULL, *drop_occurrences = NULL;	// [Claude]
	GArray		*moved = g_array_new(FALSE, FALSE, sizeof(struct moved_function));
	GArray		*gone  = g_array_new(FALSE, FALSE, sizeof(struct dead_function));
	char		*text;
	int		result;

	text = g_strdup_printf("DELETE FROM \"tu_functions\" WHERE tu_id = %ld;", tu_id);
	result = sql_exec(db, text);
	g_free(text);

	result |= prepare(db, &kept,
		"SELECT f.id, f.file_id, MIN(u.tu_id) FROM \"functions\" f "
		"JOIN \"tu_functions\" u ON u.function_id = f.id WHERE f.tu_id = ? GROUP BY f.id;");
	result |= prepare(db, &move_function,
		"UPDATE \"functions\" SET tu_id = ? WHERE id = ?;");
	result |= prepare(db, &move_skipped,
		"UPDATE \"skipped_ranges\" SET tu_id = ?1 WHERE tu_id = ?2 AND file_id = ?3 "
		"AND NOT EXISTS (SELECT 1 FROM \"skipped_ranges\" s WHERE s.tu_id = ?1 AND s.file_id = ?3);");
	// [Claude] extent columns added
	result |= prepare(db, &dead,
		"SELECT f.tree_id, t.bound_right, f.file_id, f.begin_line, f.begin_col, f.end_line, f.end_col "
		"FROM \"functions\" f JOIN \"trees\" t ON t.id = f.tree_id WHERE f.tu_id = ?;");
	result |= prepare(db, &drop_tree,
		"DELETE FROM \"trees\" WHERE id BETWEEN ? AND ?;");
	// [Claude] occurrences inside a function's extent, and their edges: both ends of an edge are in one
	// expression, so occ_a_id finds them all
#define IN_EXTENT "file_id = ?1 AND (line > ?2 OR (line = ?2 AND col >= ?3)) AND (line < ?4 OR (line = ?4 AND col < ?5))"
	result |= prepare(db, &drop_srg_edges,
		"DELETE FROM \"srg_edges\" WHERE occ_a_id IN (SELECT id FROM \"sym_locations\" WHERE " IN_EXTENT ");");
	result |= prepare(db, &drop_occurrences,
		"DELETE FROM \"sym_locations\" WHERE " IN_EXTENT ";");
#undef IN_EXTENT

	// read the definitions to move first, then move them: the query reads the rows being updated
	if(result == SQLITE_OK) {
		sqlite3_bind_int64(kept, 1, tu_id);
		while(sqlite3_step(kept) == SQLITE_ROW) {
			struct moved_function m = {
				.id	 = sqlite3_column_int64(kept, 0),
				.file_id = sqlite3_column_int64(kept, 1),
				.tu_id	 = sqlite3_column_int64(kept, 2)
			};
			g_array_append_val(moved, m);
		}

		for(unsigned int i = 0; i < moved->len && result == SQLITE_OK; i++) {
			struct moved_function *m = &g_array_index(moved, struct moved_function, i);

			sqlite3_bind_int64(move_function, 1, m->tu_id);
			sqlite3_bind_int64(move_function, 2, m->id);
			result = step_done(db, move_function, "a definition to another TU") ? 1 : SQLITE_OK;

			sqlite3_bind_int64(move_skipped, 1, m->tu_id);
			sqlite3_bind_int64(move_skipped, 2, tu_id);
			sqlite3_bind_int64(move_skipped, 3, m->file_id);
			if(step_done(db, move_skipped, "skipped ranges to another TU"))
				result = 1;
		}
	}

	// what is still the TU's no other TU defines: its trees go by their ranges
	if(result == SQLITE_OK) {
		sqlite3_bind_int64(dead, 1, tu_id);
		while(sqlite3_step(dead) == SQLITE_ROW) {
			struct dead_function d = {
				.tree_id	= sqlite3_column_int64(dead, 0),
				.bound_right	= sqlite3_column_int64(dead, 1),
				.file_id	= sqlite3_column_int64(dead, 2),	// [Claude]
				.begin_line	= sqlite3_column_int(dead, 3),
				.begin_col	= sqlite3_column_int(dead, 4),
				.end_line	= sqlite3_column_int(dead, 5),
				.end_col	= sqlite3_column_int(dead, 6)
			};
			g_array_append_val(gone, d);
		}

		for(unsigned int i = 0; i < gone->len && result == SQLITE_OK; i++) {
			struct dead_function *d = &g_array_index(gone, struct dead_function, i);

			sqlite3_bind_int64(drop_tree, 1, d->tree_id);
			sqlite3_bind_int64(drop_tree, 2, d->bound_right);
			result = step_done(db, drop_tree, "removal of a tree") ? 1 : SQLITE_OK;

			// [Claude] edges first, they are found through the occurrences
			sqlite3_stmt *drops[2] = { drop_srg_edges, drop_occurrences };
			for(int j = 0; j < 2 && result == SQLITE_OK; j++) {
				sqlite3_bind_int64(drops[j], 1, d->file_id);
				sqlite3_bind_int(drops[j], 2, d->begin_line);
				sqlite3_bind_int(drops[j], 3, d->begin_col);
				sqlite3_bind_int(drops[j], 4, d->end_line);
				sqlite3_bind_int(drops[j], 5, d->end_col);
				result = step_done(db, drops[j], "removal of SRG rows") ? 1 : SQLITE_OK;
			}
		}
	}

	sqlite3_finalize(kept);
	sqlite3_finalize(move_function);
	sqlite3_finalize(move_skipped);
	sqlite3_finalize(dead);
	sqlite3_finalize(drop_tree);
	sqlite3_finalize(drop_srg_edges);	// [Claude]
	sqlite3_finalize(drop_occurrences);	// [Claude]
	g_array_free(moved, TRUE);
	g_array_free(gone, TRUE);

	if(result != SQLITE_OK) {
		fprintf(stderr, "sql_delete_tu() - cannot remove TU %ld: %s\n", tu_id, sqlite3_errmsg(db));
		return result;
	}

	text = g_strdup_printf(
		"DELETE FROM \"calls\" WHERE caller_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"cfg_edges\" WHERE function_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"basic_blocks\" WHERE function_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"functions\" WHERE tu_id = %ld;"
		"DELETE FROM \"skipped_ranges\" WHERE tu_id = %ld;"
		"DELETE FROM \"tu_files\" WHERE tu_id = %ld;"
		"DELETE FROM \"translation_units\" WHERE id = %ld;",
		tu_id, tu_id, tu_id, tu_id, tu_id, tu_id, tu_id);

	result = sql_exec(db, text);
	g_free(text);

	return result;
}

/////////////////////////////////
// symbols.id of a USR, added when it is new; looked up once per run
long sql_symbol_id(struct collector *coll, enum symbol_kind kind, const char *usr, const char *name) {

	struct sql_statements	*sql = &coll->sql;
	gpointer		value;
	long			id = NONE;

	if(g_hash_table_lookup_extended(coll->symbol_ids, usr, NULL, &value))
		return GPOINTER_TO_INT(value);

	sqlite3_bind_text(sql->symbol_find, 1, usr, -1, SQLITE_TRANSIENT);
	if(sqlite3_step(sql->symbol_find) == SQLITE_ROW)
		id = sqlite3_column_int64(sql->symbol_find, 0);
	sqlite3_reset(sql->symbol_find);

	if(id == NONE) {
		sqlite3_bind_int(sql->symbol_insert, 1, kind);
		sqlite3_bind_text(sql->symbol_insert, 2, usr, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(sql->symbol_insert, 3, name ? name : "", -1, SQLITE_TRANSIENT);
		if(sqlite3_step(sql->symbol_insert) == SQLITE_DONE)
			id = sqlite3_last_insert_rowid(coll->db);
		else
			fprintf(stderr, "sql_symbol_id() - cannot add '%s': %s\n", usr, sqlite3_errmsg(coll->db));
		sqlite3_reset(sql->symbol_insert);
	}

	if(id != NONE)
		g_hash_table_insert(coll->symbol_ids, g_strdup(usr), GINT_TO_POINTER(id));

	return id;
}

/////////////////////////////////
// The stored definition with this USR in this file, NONE when there is none
long sql_find_function(struct collector *coll, const char *usr, long file_id) {

	struct sql_statements	*sql = &coll->sql;
	long			id = NONE;

	sqlite3_bind_text(sql->function_find, 1, usr, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(sql->function_find, 2, file_id);
	if(sqlite3_step(sql->function_find) == SQLITE_ROW)
		id = sqlite3_column_int64(sql->function_find, 0);
	sqlite3_reset(sql->function_find);

	return id;
}

/////////////////////////////////
// Record that the current TU defines a function
int sql_add_tu_function(struct collector *coll, long function_id) {

	struct sql_statements	*sql = &coll->sql;

	sqlite3_bind_int64(sql->tu_function_insert, 1, coll->tu_id);
	sqlite3_bind_int64(sql->tu_function_insert, 2, function_id);

	return step_done(coll->db, sql->tu_function_insert, "the function to its TU");
}

/////////////////////////////////
long sql_insert_tu(struct collector *coll, long file_id, GBytes *args_hash) {

	struct sql_statements	*sql = &coll->sql;
	gsize			hash_len = 0;
	const void		*hash = g_bytes_get_data(args_hash, &hash_len);
	long			id = NONE;

	sqlite3_bind_int64(sql->tu_insert, 1, file_id);
	sqlite3_bind_blob(sql->tu_insert, 2, hash, hash_len, SQLITE_TRANSIENT);
	if(sqlite3_step(sql->tu_insert) == SQLITE_DONE)
		id = sqlite3_last_insert_rowid(coll->db);
	else
		fprintf(stderr, "sql_insert_tu() - %s\n", sqlite3_errmsg(coll->db));
	sqlite3_reset(sql->tu_insert);

	return id;
}

/////////////////////////////////
static void bind_extent(sqlite3_stmt *stmt, int first, const struct extent *ext) {

	sqlite3_bind_int64(stmt, first,     ext->file_id);
	sqlite3_bind_int(stmt,   first + 1, ext->begin_line);
	sqlite3_bind_int(stmt,   first + 2, ext->begin_col);
	sqlite3_bind_int(stmt,   first + 3, ext->end_line);
	sqlite3_bind_int(stmt,   first + 4, ext->end_col);

	return;
}

/////////////////////////////////
static void bind_id(sqlite3_stmt *stmt, int col, long base, long idx) {

	if(idx == NONE)
		sqlite3_bind_null(stmt, col);
	else
		sqlite3_bind_int64(stmt, col, base + idx);

	return;
}

/////////////////////////////////
static int step_done(sqlite3 *db, sqlite3_stmt *stmt, const char *what) {

	int result = sqlite3_step(stmt);
	sqlite3_reset(stmt);

	if(result != SQLITE_DONE) {
		fprintf(stderr, "sql_insert_function() - cannot add %s: %s\n", what, sqlite3_errmsg(db));
		return 1;
	}

	return 0;
}

/////////////////////////////////
// A collected function: its nodes, the function row, blocks, edges and calls
int sql_insert_function(struct collector *coll, struct function_data *fd) {

	struct sql_statements	*sql = &coll->sql;
	sqlite3			*db = coll->db;
	long			base = coll->next_node_id;
	int			errors = 0;

	if(fd->nodes->len == 0)
		return 0;

	for(unsigned int i = 0; i < fd->nodes->len; i++) {
		struct node *node = &g_array_index(fd->nodes, struct node, i);

		sqlite3_bind_int64(sql->node_insert, 1, base + i);
		sqlite3_bind_int(sql->node_insert, 2, node->kind);
		bind_id(sql->node_insert, 3, base, node->op[0]);
		bind_id(sql->node_insert, 4, base, node->op[1]);
		bind_id(sql->node_insert, 5, base, node->op[2]);
		sqlite3_bind_int64(sql->node_insert, 6, base + node->bound_right);
		sqlite3_bind_int(sql->node_insert, 7, node->depth);
		bind_extent(sql->node_insert, 8, &node->ext);
		sqlite3_bind_int(sql->node_insert, 13, node->ext.flags);
		errors += step_done(db, sql->node_insert, "a node");
	}
	coll->next_node_id = base + fd->nodes->len;

	sqlite3_bind_int64(sql->function_insert, 1, coll->tu_id);
	sqlite3_bind_int64(sql->function_insert, 2, sql_symbol_id(coll, SK_function, fd->usr, fd->name));
	sqlite3_bind_int64(sql->function_insert, 3, base);
	bind_extent(sql->function_insert, 4, &fd->ext);
	if(step_done(db, sql->function_insert, "the function"))
		return 1;
	long function_id = sqlite3_last_insert_rowid(db);
	errors += sql_add_tu_function(coll, function_id);

	// the TU keeps its skipped ranges for the files it stores definitions from
	g_hash_table_add(coll->collected_files, GINT_TO_POINTER(fd->ext.file_id));

	// Block ids come from the database, in block order
	long block_ids[fd->blocks->len + 1];
	for(unsigned int i = 0; i < fd->blocks->len; i++) {
		struct block *block = &g_array_index(fd->blocks, struct block, i);
		sqlite3_stmt *stmt = sql->block_insert;

		sqlite3_bind_int64(stmt, 1, function_id);
		sqlite3_bind_int(stmt, 2, block->kind);
		sqlite3_bind_int(stmt, 3, block->branch_depth);
		sqlite3_bind_int(stmt, 4, block->loop_depth);
		bind_id(stmt, 5, base, block->first_node);
		bind_id(stmt, 6, base, block->last_node);
		errors += step_done(db, stmt, "a block");
		block_ids[i] = sqlite3_last_insert_rowid(db);
	}

	sqlite3_bind_int64(sql->function_set_blocks, 1, block_ids[fd->entry]);
	sqlite3_bind_int64(sql->function_set_blocks, 2, block_ids[fd->exit]);
	sqlite3_bind_int64(sql->function_set_blocks, 3, function_id);
	errors += step_done(db, sql->function_set_blocks, "the entry and exit blocks");

	for(unsigned int i = 0; i < fd->edges->len; i++) {
		struct edge *edge = &g_array_index(fd->edges, struct edge, i);

		sqlite3_bind_int64(sql->edge_insert, 1, function_id);
		sqlite3_bind_int(sql->edge_insert, 2, edge->flags);
		sqlite3_bind_int64(sql->edge_insert, 3, block_ids[edge->origin]);
		sqlite3_bind_int64(sql->edge_insert, 4, block_ids[edge->dest]);
		errors += step_done(db, sql->edge_insert, "an edge");
	}

	for(unsigned int i = 0; i < fd->calls->len; i++) {
		struct call_site *call = &g_array_index(fd->calls, struct call_site, i);

		if(call->block == NONE)
			continue;

		sqlite3_bind_int64(sql->call_insert, 1, base + call->node);
		sqlite3_bind_int64(sql->call_insert, 2, function_id);
		if(call->usr)
			sqlite3_bind_int64(sql->call_insert, 3, sql_symbol_id(coll, call->kind, call->usr, call->name));
		else
			sqlite3_bind_null(sql->call_insert, 3);
		errors += step_done(db, sql->call_insert, "a call");
	}

	// [Claude] occurrence ids come from the database; one already there (a macro expansion naming the symbol
	// more than once) is reused
	long *occ_ids = g_new(long, fd->occurrences->len + 1);
	for(unsigned int i = 0; i < fd->occurrences->len; i++) {
		struct occurrence *occ = &g_array_index(fd->occurrences, struct occurrence, i);
		long symbol_id = sql_symbol_id(coll, occ->kind, occ->usr, occ->name);

		occ_ids[i] = NONE;

		sqlite3_bind_int64(sql->occurrence_insert, 1, symbol_id);
		sqlite3_bind_int64(sql->occurrence_insert, 2, occ->file_id);
		sqlite3_bind_int(sql->occurrence_insert, 3, occ->line);
		sqlite3_bind_int(sql->occurrence_insert, 4, occ->col);
		if(step_done(db, sql->occurrence_insert, "an occurrence")) {
			errors++;
			continue;
		}

		if(sqlite3_changes(db)) {
			occ_ids[i] = sqlite3_last_insert_rowid(db);
			continue;
		}

		sqlite3_bind_int64(sql->occurrence_find, 1, occ->file_id);
		sqlite3_bind_int(sql->occurrence_find, 2, occ->line);
		sqlite3_bind_int(sql->occurrence_find, 3, occ->col);
		sqlite3_bind_int64(sql->occurrence_find, 4, symbol_id);
		if(sqlite3_step(sql->occurrence_find) == SQLITE_ROW)
			occ_ids[i] = sqlite3_column_int64(sql->occurrence_find, 0);
		sqlite3_reset(sql->occurrence_find);
	}

	// [Claude] adirectional: stored once, lower occurrence id first; an edge collapsed onto one occurrence is dropped
	for(unsigned int i = 0; i < fd->srg_edges->len; i++) {
		struct srg_edge *edge = &g_array_index(fd->srg_edges, struct srg_edge, i);
		long a = occ_ids[edge->a];
		long b = occ_ids[edge->b];

		if(a == NONE || b == NONE || a == b)
			continue;

		sqlite3_bind_int64(sql->srg_edge_insert, 1, a < b ? a : b);
		sqlite3_bind_int64(sql->srg_edge_insert, 2, a < b ? b : a);
		sqlite3_bind_int(sql->srg_edge_insert, 3, edge->kind);
		errors += step_done(db, sql->srg_edge_insert, "an SRG edge");
	}
	g_free(occ_ids);

	return errors;
}
