#include<stdio.h>
#include<stdlib.h>
#include<string.h>
#include<unistd.h>
#include<limits.h>
#include<glib.h>
#include<clang-c/Index.h>
#include<clang-c/CXCompilationDatabase.h>

#include "sapling.h"

// sapling: source structure of every TU in a compile database, for analysis viewing
//
// Usage: sapling -b <build dir> [-d database] [-r root] [-t source file]... [-a] [-f]
//	-b		directory holding compile_commands.json
//	-d		database file, default ./sapling.db
//	-r		project root: files under it are native, default the build dir
//	-t		collect only this TU; repeat it for more, default every entry
//	-a		collect functions from every file, not only native ones
//	-f		recollect TUs that are up to date
//	-h		this help
//
// A function defined in a header is stored once, by the first TU that defines it; the TUs after it only
// record that they define it too

////////////////////
static const char *cxerr_str[] = { "success", "failure", "crashed", "invalid arguments", "AST read error" };

////////////////////
// Usage and help, -h to stdout, mistakes to stderr
static void usage(const char *name, FILE *out, int status) {

	fprintf(out,
		"Usage: %s -b <build dir> [-d database] [-r root] [-t source file]... [-a] [-f]\n"
		"  -b  directory holding compile_commands.json\n"
		"  -d  database file, default ./sapling.db\n"
		"  -r  project root: files under it are native, default the build dir\n"
		"  -t  collect only this TU; repeat it for more, default every entry\n"
		"  -a  collect functions from every file, not only native ones\n"
		"  -f  recollect TUs that are up to date\n"
		"  -h  this help\n",
		name);
	exit(status);
}

////////////////////
// Resolved path, g_free() it; the path as given when it can't be resolved
static char * resolve_path(const char *dir, const char *path) {

	char *joined = g_path_is_absolute(path) ? g_strdup(path) : g_build_filename(dir, path, NULL);
	char *real = realpath(joined, NULL);

	if(real) {
		g_free(joined);
		joined = g_strdup(real);
		free(real);
	}

	return joined;
}

////////////////////
// SHA1 of the compile directory and arguments
static GBytes * hash_arguments(const char *dir, const char **args, unsigned int n_args) {

	GChecksum *checksum = g_checksum_new(G_CHECKSUM_SHA1);

	g_checksum_update(checksum, (const guchar *) dir, strlen(dir) + 1);
	for(unsigned int i = 0; i < n_args; i++)
		g_checksum_update(checksum, (const guchar *) args[i], strlen(args[i]) + 1);

	guint8	digest[20];
	gsize	digest_len = sizeof(digest);
	g_checksum_get_digest(checksum, digest, &digest_len);
	g_checksum_free(checksum);

	return g_bytes_new(digest, digest_len);
}

////////////////////
static char * cx_strdup(CXString cxstring) {

	char *copy = g_strdup(clang_getCString(cxstring));
	clang_disposeString(cxstring);

	return copy;
}

////////////////////
static void free_function_data(struct function_data *fd) {

	for(unsigned int i = 0; i < fd->calls->len; i++) {
		struct call_site *call = &g_array_index(fd->calls, struct call_site, i);
		g_free(call->usr);
		g_free(call->name);
	}

	// [Claude] occurrences own their USR and name
	for(unsigned int i = 0; i < fd->occurrences->len; i++) {
		struct occurrence *occ = &g_array_index(fd->occurrences, struct occurrence, i);
		g_free(occ->usr);
		g_free(occ->name);
	}
	g_array_free(fd->occurrences, TRUE);
	g_array_free(fd->srg_edges, TRUE);

	g_array_free(fd->nodes, TRUE);
	g_array_free(fd->blocks, TRUE);
	g_array_free(fd->edges, TRUE);
	g_array_free(fd->calls, TRUE);
	g_array_free(fd->gotos, TRUE);
	g_free(fd->name);
	g_free(fd->usr);

	return;
}

////////////////////
// One function definition: tree, CFG, database rows
static int collect_function(struct collector *coll, CXCursor cursor) {

	struct function_data fd = {
		.cursor	= cursor,
		.name	= cx_strdup(clang_getCursorSpelling(cursor)),
		.usr	= cx_strdup(clang_getCursorUSR(cursor)),
		.nodes	= g_array_new(FALSE, FALSE, sizeof(struct node)),
		.blocks	= g_array_new(FALSE, FALSE, sizeof(struct block)),
		.edges	= g_array_new(FALSE, FALSE, sizeof(struct edge)),
		.calls	= g_array_new(FALSE, FALSE, sizeof(struct call_site)),
		.gotos	= g_array_new(FALSE, FALSE, sizeof(long)),
		.occurrences	= g_array_new(FALSE, FALSE, sizeof(struct occurrence)),	// [Claude]
		.srg_edges	= g_array_new(FALSE, FALSE, sizeof(struct srg_edge)),	// [Claude]
		.entry	= NONE,
		.exit	= NONE
	};

	get_cursor_extent(coll, cursor, &fd.ext);

	build_function_tree(coll, &fd);
	build_function_cfg(&fd);
	build_function_srg(coll, &fd);		// [Claude]
	int errors = sql_insert_function(coll, &fd);

	free_function_data(&fd);

	return errors;
}

////////////////////
// Function definitions at the top level of the TU, from native files unless -a
static enum CXChildVisitResult tu_visitor(CXCursor cursor, CXCursor parent, CXClientData data) {

	struct collector *coll = data;

	if(clang_getCursorKind(cursor) != CXCursor_FunctionDecl || !clang_isCursorDefinition(cursor))
		return CXChildVisit_Continue;

	if(!coll->all_functions) {
		CXFile		file;
		unsigned int	line, col, offset;

		clang_getExpansionLocation(clang_getCursorLocation(cursor), &file, &line, &col, &offset);
		if(file == NULL)
			return CXChildVisit_Continue;

		char *path = cxfile_path(file);
		int native = path_is_native(coll, path);
		g_free(path);

		if(!native)
			return CXChildVisit_Continue;
	}

	// a definition already stored (a header's, collected by an earlier TU) is only recorded as defined here;
	// its file is the one its extent starts in, as collect_function stores it
	struct extent	ext;
	CXString	cxusr = clang_getCursorUSR(cursor);

	get_extent(coll, clang_getCursorExtent(cursor), &ext);
	long existing = sql_find_function(coll, clang_getCString(cxusr), ext.file_id);
	clang_disposeString(cxusr);

	if(existing != NONE) {
		sql_add_tu_function(coll, existing);
		return CXChildVisit_Continue;
	}

	collect_function(coll, cursor);

	return CXChildVisit_Continue;
}

////////////////////
// Errors from parsing, printed; returns the number of errors
static int report_diagnostics(CXTranslationUnit tu, const char *source) {

	int n_errors = 0;

	for(unsigned int i = 0; i < clang_getNumDiagnostics(tu); i++) {
		CXDiagnostic diag = clang_getDiagnostic(tu, i);

		if(clang_getDiagnosticSeverity(diag) >= CXDiagnostic_Error) {
			CXString text = clang_formatDiagnostic(diag, clang_defaultDiagnosticDisplayOptions());
			fprintf(stderr, "%s\n", clang_getCString(text));
			clang_disposeString(text);
			n_errors++;
		}
		clang_disposeDiagnostic(diag);
	}

	if(n_errors)
		fprintf(stderr, "%s: %d error%s while parsing, results may be incomplete\n", source, n_errors, n_errors == 1 ? "" : "s");

	return n_errors;
}

////////////////////
// One compile command: parse, then replace whatever was collected for the TU before
// Returns 0 collected, 1 up to date, -1 failed
static int collect_tu(struct collector *coll, const char *dir, const char *source, const char **args, unsigned int n_args) {

	GBytes	*args_hash = hash_arguments(dir, args, n_args);
	long	file_id = file_id_for_path(coll, source);
	long	old_tu = NONE;
	int	status = 0;

	if(sql_tu_is_current(coll, file_id, args_hash, &old_tu) && !coll->force) {
		g_bytes_unref(args_hash);
		return 1;
	}

	char cwd[PATH_MAX];
	if(getcwd(cwd, sizeof(cwd)) == NULL || chdir(dir)) {
		fprintf(stderr, "collect_tu() - cannot change to directory '%s': %m\n", dir);
		g_bytes_unref(args_hash);
		return -1;
	}

	unsigned int flags = CXTranslationUnit_DetailedPreprocessingRecord | CXTranslationUnit_KeepGoing;
	enum CXErrorCode result = clang_parseTranslationUnit2FullArgv(coll->index, NULL, args, n_args, NULL, 0, flags, &coll->tu);

	if(chdir(cwd))
		fprintf(stderr, "collect_tu() - cannot change back to '%s': %m\n", cwd);

	if(result != CXError_Success) {
		fprintf(stderr, "%s: cannot parse: %s\n", source, cxerr_str[result <= CXError_ASTReadError ? result : CXError_Failure]);
		g_bytes_unref(args_hash);
		return -1;
	}

	report_diagnostics(coll->tu, source);

	sql_exec(coll->db, "BEGIN;");

	if(old_tu != NONE)
		sql_delete_tu(coll->db, old_tu);

	coll->tu_id = sql_insert_tu(coll, file_id, args_hash);
	if(coll->tu_id == NONE) {
		status = -1;
	}
	else {
		g_hash_table_remove_all(coll->collected_files);
		collect_inclusions(coll);
		clang_visitChildren(clang_getTranslationUnitCursor(coll->tu), &tu_visitor, coll);
		collect_skipped_ranges(coll);
	}

	sql_exec(coll->db, status ? "ROLLBACK;" : "COMMIT;");

	clang_disposeTranslationUnit(coll->tu);
	coll->tu = NULL;
	g_bytes_unref(args_hash);

	return status;
}

////////////////////////////////////////
int main(int argc,char **argv) {

	const char	*db_file = "sapling.db";
	const char	*root = NULL;
	const char	*build_dir = NULL;
	int		all_functions = 0, force = 0;
	int		opt;

	// Source files named with -t, resolved
	GHashTable *wanted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	while((opt = getopt(argc, argv, "b:d:r:t:afh")) != -1) {
		switch(opt) {
			case 'b':	build_dir = optarg;					break;
			case 'd':	db_file = optarg;					break;
			case 'r':	root = optarg;						break;
			case 't':	g_hash_table_add(wanted, resolve_path(".", optarg));	break;
			case 'a':	all_functions = 1;					break;
			case 'f':	force = 1;						break;
			case 'h':	usage(argv[0], stdout, 0);				break;
			default:	usage(argv[0], stderr, 1);
		}
	}
	if(build_dir == NULL || optind < argc)
		usage(argv[0], stderr, 1);

	struct collector coll = {
		.root		 = resolve_path(".", root ? root : build_dir),
		.all_functions	 = all_functions,
		.force		 = force,
		.file_ids	 = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
		.file_hashes	 = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, (GDestroyNotify) g_bytes_unref),
		.symbol_ids	 = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
		.collected_files = g_hash_table_new(g_direct_hash, g_direct_equal),
		.tu_id		= NONE
	};

	CXCompilationDatabase_Error	db_error;
	CXCompilationDatabase		cdb = clang_CompilationDatabase_fromDirectory(build_dir, &db_error);

	if(db_error != CXCompilationDatabase_NoError) {
		fprintf(stderr, "Cannot load compile_commands.json from '%s'\n", build_dir);
		return 1;
	}

	if(sql_db_open(&coll.db, db_file) != SQLITE_OK)
		return 1;
	if(sql_prepare(coll.db, &coll.sql) != SQLITE_OK)
		return 1;

	coll.next_node_id = sql_next_node_id(coll.db);
	coll.index = clang_createIndex(0, 0);

	CXCompileCommands	commands = clang_CompilationDatabase_getAllCompileCommands(cdb);
	unsigned int		n_commands = clang_CompileCommands_getSize(commands);
	GHashTable		*done = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	int			n_collected = 0, n_current = 0, n_failed = 0;

	for(unsigned int i = 0; i < n_commands; i++) {
		CXCompileCommand command = clang_CompileCommands_getCommand(commands, i);

		char *dir    = cx_strdup(clang_CompileCommand_getDirectory(command));
		char *file   = cx_strdup(clang_CompileCommand_getFilename(command));
		char *source = resolve_path(dir, file);

		// A file compiled more than once: the first entry wins
		if((g_hash_table_size(wanted) && !g_hash_table_contains(wanted, source)) || g_hash_table_contains(done, source)) {
			g_free(dir);
			g_free(file);
			g_free(source);
			continue;
		}

		unsigned int n_args = clang_CompileCommand_getNumArgs(command);
		char *args[n_args + 1];
		for(unsigned int a = 0; a < n_args; a++)
			args[a] = cx_strdup(clang_CompileCommand_getArg(command, a));
		args[n_args] = NULL;

		fprintf(stderr, "[%u/%u] %s\n", i + 1, n_commands, source);
		int status = collect_tu(&coll, dir, source, (const char **) args, n_args);
		if(status == 0)
			n_collected++;
		else if(status == 1)
			n_current++;
		else
			n_failed++;

		for(unsigned int a = 0; a < n_args; a++)
			g_free(args[a]);
		g_hash_table_add(done, source);
		g_free(dir);
		g_free(file);
	}

	fprintf(stderr, "%d collected, %d up to date, %d failed\n", n_collected, n_current, n_failed);

	clang_CompileCommands_dispose(commands);
	clang_CompilationDatabase_dispose(cdb);
	clang_disposeIndex(coll.index);

	sql_finalize(&coll.sql);
	sqlite3_close(coll.db);

	g_hash_table_destroy(done);
	g_hash_table_destroy(wanted);
	g_hash_table_destroy(coll.file_ids);
	g_hash_table_destroy(coll.file_hashes);
	g_hash_table_destroy(coll.symbol_ids);
	g_hash_table_destroy(coll.collected_files);
	g_free(coll.root);

	return n_failed ? 1 : 0;
}
