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

		if(result != SQLITE_OK) {
			sqlite3_close(*db);
			*db = NULL;
		}
	}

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
		"UPDATE \"files\" SET hash = ? WHERE id = ?;");
	result |= prepare(db, &sql->tu_find,
		"SELECT id, args_hash FROM \"translation_units\" WHERE file_id = ?;");
	result |= prepare(db, &sql->tu_insert,
		"INSERT INTO \"translation_units\" (file_id, args_hash) VALUES (?,?);");
	result |= prepare(db, &sql->tu_files_find,
		"SELECT f.id, f.name, t.hash FROM \"tu_files\" t JOIN \"files\" f ON f.id = t.file_id WHERE t.tu_id = ?;");
	result |= prepare(db, &sql->tu_file_insert,
		"INSERT OR REPLACE INTO \"tu_files\" (tu_id, file_id, hash) VALUES (?,?,?);");
	result |= prepare(db, &sql->skipped_insert,
		"INSERT INTO \"skipped_ranges\" (tu_id, file_id, begin_line, begin_col, end_line, end_col) VALUES (?,?,?,?,?,?);");
	result |= prepare(db, &sql->node_insert,
		"INSERT INTO \"trees\" (id, tu_id, e_node_kind, op_a, op_b, op_c, bound_right, depth, "
		"file_id, begin_line, begin_col, end_line, end_col, flags) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?);");
	result |= prepare(db, &sql->function_insert,
		"INSERT INTO \"functions\" (tu_id, name, usr, tree_id, file_id, begin_line, begin_col, end_line, end_col) "
		"VALUES (?,?,?,?,?,?,?,?,?);");
	result |= prepare(db, &sql->function_set_blocks,
		"UPDATE \"functions\" SET entry_block_id = ?, exit_block_id = ? WHERE id = ?;");
	result |= prepare(db, &sql->block_insert,
		"INSERT INTO \"basic_blocks\" (function_id, e_block_kind, branch_depth, loop_depth, first_node_id, last_node_id, "
		"file_id, begin_line, begin_col, end_line, end_col) VALUES (?,?,?,?,?,?,?,?,?,?,?);");
	result |= prepare(db, &sql->edge_insert,
		"INSERT INTO \"cfg_edges\" (function_id, flags, origin_id, dest_id) VALUES (?,?,?,?);");
	result |= prepare(db, &sql->call_insert,
		"INSERT INTO \"calls\" (origin_id, node_id, caller_func_id, callee_usr, callee_name) VALUES (?,?,?,?,?);");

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
// Whether a TU is collected and up to date: same arguments, and every file it read unchanged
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
		long		id   = sqlite3_column_int64(sql->tu_files_find, 0);
		const char	*name = (const char *) sqlite3_column_text(sql->tu_files_find, 1);
		GBytes		*now = file_current_hash(coll, id, name);

		current = blob_equal(sqlite3_column_blob(sql->tu_files_find, 2), sqlite3_column_bytes(sql->tu_files_find, 2), now);
	}
	sqlite3_reset(sql->tu_files_find);

	return current;
}

/////////////////////////////////
// Remove everything collected for a TU
int sql_delete_tu(sqlite3 *db, long tu_id) {

	char *text = g_strdup_printf(
		"DELETE FROM \"calls\" WHERE caller_func_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"cfg_edges\" WHERE function_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"basic_blocks\" WHERE function_id IN (SELECT id FROM \"functions\" WHERE tu_id = %ld);"
		"DELETE FROM \"functions\" WHERE tu_id = %ld;"
		"DELETE FROM \"trees\" WHERE tu_id = %ld;"
		"DELETE FROM \"skipped_ranges\" WHERE tu_id = %ld;"
		"DELETE FROM \"tu_files\" WHERE tu_id = %ld;"
		"DELETE FROM \"translation_units\" WHERE id = %ld;",
		tu_id, tu_id, tu_id, tu_id, tu_id, tu_id, tu_id, tu_id);

	int result = sql_exec(db, text);
	g_free(text);

	return result;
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
		sqlite3_bind_int64(sql->node_insert, 2, coll->tu_id);
		sqlite3_bind_int(sql->node_insert, 3, node->kind);
		bind_id(sql->node_insert, 4, base, node->op[0]);
		bind_id(sql->node_insert, 5, base, node->op[1]);
		bind_id(sql->node_insert, 6, base, node->op[2]);
		sqlite3_bind_int64(sql->node_insert, 7, base + node->bound_right);
		sqlite3_bind_int(sql->node_insert, 8, node->depth);
		bind_extent(sql->node_insert, 9, &node->ext);
		sqlite3_bind_int(sql->node_insert, 14, node->ext.flags);
		errors += step_done(db, sql->node_insert, "a node");
	}
	coll->next_node_id = base + fd->nodes->len;

	sqlite3_bind_int64(sql->function_insert, 1, coll->tu_id);
	sqlite3_bind_text(sql->function_insert, 2, fd->name, -1, SQLITE_STATIC);
	sqlite3_bind_text(sql->function_insert, 3, fd->usr, -1, SQLITE_STATIC);
	sqlite3_bind_int64(sql->function_insert, 4, base);
	bind_extent(sql->function_insert, 5, &fd->ext);
	if(step_done(db, sql->function_insert, "the function"))
		return 1;
	long function_id = sqlite3_last_insert_rowid(db);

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
		if(block->has_extent) {
			bind_extent(stmt, 7, &block->ext);
		}
		else {
			for(int col = 7; col <= 11; col++)
				sqlite3_bind_null(stmt, col);
		}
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

		sqlite3_bind_int64(sql->call_insert, 1, block_ids[call->block]);
		sqlite3_bind_int64(sql->call_insert, 2, base + call->node);
		sqlite3_bind_int64(sql->call_insert, 3, function_id);
		sqlite3_bind_text(sql->call_insert, 4, call->usr, -1, SQLITE_STATIC);
		sqlite3_bind_text(sql->call_insert, 5, call->name, -1, SQLITE_STATIC);
		errors += step_done(db, sql->call_insert, "a call");
	}

	return errors;
}
