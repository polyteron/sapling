-- Sapling: source structure for analysis viewing, a subset of the Redwood schema
--
-- One database per project, every TU of compile_commands.json, written by one libclang pass per TU:
-- functions, control nodes with extents, basic blocks and CFG edges, call sites, preprocessor-skipped ranges.
-- No types, declarations or scoping. Node kinds keep Redwood's numbering.
--
-- Extents are inline: file_id, begin line/col, end line/col; lines and columns are 1-based, clang columns (bytes),
-- the end is the position just past the last character.
-- A node or block that comes from a macro expansion carries the expansion location.

-- PRAGMA foreign_keys = ON

-- KEY/VALUES
-- clang_version
-- compile_db		(path of compile_commands.json)
-- collector_version
-- created		(date)

----------------------------------------
DROP TABLE IF EXISTS "meta";
----------------------------------------
CREATE TABLE "meta" (
        key             TEXT,
        value           TEXT
) STRICT;


----------------------------------------
DROP TABLE IF EXISTS "e_file_origin";
----------------------------------------
CREATE TABLE "e_file_origin" (
	id 	INTEGER	PRIMARY KEY,
	label	TEXT NOT NULL
) STRICT;
----------
INSERT INTO "e_file_origin" (id, label) VALUES
	(0,'none'),	-- no origin or unknown
	(1,'native'),	-- part of the project being built
	(2,'compiler'), -- from the compiler's tools directory
	(3,'system'),	-- clang's system headers
	(4,'extern');	-- anything else: /usr/include, library headers

----------------------------------------
DROP TABLE IF EXISTS "files";
----------------------------------------
CREATE TABLE "files" (
        id              INTEGER PRIMARY KEY,
        -- none,  native, compiler, system, extern
        e_origin_id	INTEGER REFERENCES e_file_origin(id),
        -- resolved path
        name            TEXT NOT NULL UNIQUE,
        hash            BLOB
) STRICT;
-----
INSERT INTO "files" (id, e_origin_id, name) VALUES
	(0,0,'<built-in>');

----------------------------------------
DROP TABLE IF EXISTS "translation_units";
----------------------------------------
CREATE TABLE "translation_units" (
        id            		INTEGER PRIMARY KEY,
	file_id			INTEGER NOT NULL REFERENCES files(id),
	-- hash of the compile directory and arguments; a TU is stale when it changes
	args_hash		BLOB,

	UNIQUE(file_id)
) STRICT;

-- Every file a TU reads, the TU's own file included
-- hash is the file's hash when the TU was collected: the TU is stale when a file's current hash differs
----------------------------------------
DROP TABLE IF EXISTS "tu_files";
----------------------------------------
CREATE TABLE "tu_files" (
	tu_id		INTEGER NOT NULL REFERENCES translation_units(id),
	file_id		INTEGER NOT NULL REFERENCES files(id),
	hash		BLOB,
	PRIMARY KEY (tu_id, file_id)
) WITHOUT ROWID, STRICT;


-- PREPROCESSOR ----------------------------------------------------

-- Ranges the preprocessor skipped in a TU (clang_getSkippedRanges), per file
----------------------------------------
DROP TABLE IF EXISTS "skipped_ranges";
----------------------------------------
CREATE TABLE "skipped_ranges" (
	tu_id		INTEGER NOT NULL REFERENCES translation_units(id),
	file_id		INTEGER NOT NULL REFERENCES files(id),
	begin_line	INTEGER NOT NULL,
	begin_col	INTEGER NOT NULL,
	end_line	INTEGER NOT NULL,
	end_col		INTEGER NOT NULL
) STRICT;
CREATE INDEX "skipped_ranges_file" ON "skipped_ranges" (file_id, tu_id);


-- STRUCTURE -------------------------------------------------------

----------------------------------------
DROP TABLE IF EXISTS "e_tree_kind";
----------------------------------------
CREATE TABLE "e_tree_kind" (
        id      INTEGER PRIMARY KEY,
        label   TEXT NOT NULL
) STRICT;
----------
-- Redwood's statement kinds and ids; expressions are only recorded as conditions and call sites
INSERT INTO "e_tree_kind" (id, label) VALUES
    -- 0x00-0x1F statements
    -- 0x00 basic
    (0x00, 'noop'),
    (0x01, 'block'),
    (0x02, 'decl'),
    (0x03, 'label'),
    (0x04, 'asm'),
    -- 0x08 selection
    (0x08, 'if'),
    (0x09, 'switch'),
    (0x0A, 'case'),
    (0x0B, 'default'),
    (0x0C, 'case_range'),
    -- 0x10 loops
    (0x10, 'while'),
    (0x11, 'do'),
    (0x12, 'for'),
    -- 0x18 jumps
    (0x18, 'break'),
    (0x19, 'continue'),
    (0x1A, 'return'),
    (0x1B, 'goto'),
    (0x1C, 'goto_ind'),
    -- Sapling only: an expression statement or condition recorded by extent, without its subtree
    (0x1F, 'expr'),
    -- 0x70 other expressions
    (0x72, 'call');

-- Nested set: id is bound_left, a subtree is the range [id, bound_right]
-- op slots, node ids:
--	if		op_a cond, op_b then, op_c else
--	for		op_a init, op_b cond, op_c incr; body by containment
--	while do switch	op_a cond; body by containment
--	case		op_a value expression
--	goto		op_a label node
-- case, default and label are contained by their parents
----------------------------------------
DROP TABLE IF EXISTS "trees";
----------------------------------------
CREATE TABLE "trees" (
        id              INTEGER PRIMARY KEY, -- also 'bound_left'
	tu_id		INTEGER NOT NULL REFERENCES translation_units(id),
        e_node_kind     INTEGER NOT NULL REFERENCES e_tree_kind(id),
        op_a		INTEGER,
        op_b		INTEGER,
        op_c		INTEGER,
        bound_right     INTEGER NOT NULL,
        "depth"         INTEGER NOT NULL,

	-- extent
	file_id		INTEGER NOT NULL REFERENCES files(id),
	begin_line	INTEGER NOT NULL,
	begin_col	INTEGER NOT NULL,
	end_line	INTEGER NOT NULL,
	end_col		INTEGER NOT NULL,
	-- bits:
	--	0	from_macro	extent is the macro expansion location
	flags		INTEGER NOT NULL DEFAULT 0
) STRICT;
CREATE INDEX "trees_extent" ON "trees" (file_id, begin_line);
CREATE INDEX "trees_tu" ON "trees" (tu_id);

----------------------------------------
DROP TABLE IF EXISTS "functions";
----------------------------------------
CREATE TABLE "functions" (
        id              INTEGER PRIMARY KEY,
	tu_id		INTEGER NOT NULL REFERENCES translation_units(id),
        name            TEXT NOT NULL,
	usr		TEXT NOT NULL,

	-- body, the root node of the function's tree
	tree_id		INTEGER NOT NULL REFERENCES trees(id),
	entry_block_id	INTEGER REFERENCES basic_blocks(id),
	exit_block_id	INTEGER REFERENCES basic_blocks(id),

	-- extent, signature through closing brace
	file_id		INTEGER NOT NULL REFERENCES files(id),
	begin_line	INTEGER NOT NULL,
	begin_col	INTEGER NOT NULL,
	end_line	INTEGER NOT NULL,
	end_col		INTEGER NOT NULL,

	-- static inline functions in headers appear once per TU
	UNIQUE(tu_id, usr)
) STRICT;
CREATE INDEX "functions_extent" ON "functions" (file_id, begin_line);


-- CONTROL FLOW GRAPHS ---------------------------------------------

----------------------------------------
DROP TABLE IF EXISTS "e_block_kind";
----------------------------------------
CREATE TABLE "e_block_kind" (
	id	INTEGER PRIMARY KEY,
	label	TEXT NOT NULL
) STRICT;
----------
INSERT INTO "e_block_kind" (id, label) VALUES
	(0, 'normal'),
	(1, 'f_entry'),
	(2, 'f_exit'),
	(3, 'eval'),		-- if or switch condition
	(4, 'loop_eval'),	-- the main condition for starting/repeating a loop
	(5, 'loop_iter'),	-- for loop iterator
	(6, 'case'),
	(7, 'default'),
	(8, 'return');

----------------------------------------
DROP TABLE IF EXISTS "basic_blocks";
----------------------------------------
CREATE TABLE "basic_blocks" (
	id			INTEGER PRIMARY KEY,
	function_id		INTEGER NOT NULL REFERENCES functions(id),
	e_block_kind		INTEGER NOT NULL REFERENCES e_block_kind(id),

	branch_depth		INTEGER NOT NULL,
	loop_depth		INTEGER NOT NULL DEFAULT 0,

	-- statements in the block, first and last node ids; NULL for f_entry/f_exit
	first_node_id		INTEGER REFERENCES trees(id),
	last_node_id		INTEGER REFERENCES trees(id),

	-- extent, NULL for f_entry/f_exit
	file_id			INTEGER REFERENCES files(id),
	begin_line		INTEGER,
	begin_col		INTEGER,
	end_line		INTEGER,
	end_col			INTEGER
) STRICT;
CREATE INDEX "basic_blocks_extent" ON "basic_blocks" (file_id, begin_line);
CREATE INDEX "basic_blocks_function" ON "basic_blocks" (function_id);

----------------------------------------
DROP TABLE IF EXISTS "cfg_edges";
----------------------------------------
CREATE TABLE "cfg_edges" (
	id		INTEGER PRIMARY KEY,
	function_id	INTEGER NOT NULL REFERENCES functions(id),

	-- bits:
	--	0	regular		fall-through to the next block
	--	1	branch		result of a positive evaluation (the true side)
	--	2	loop		branches into a loop
	--	3	repeat		repeats the loop
	--	4	break		exits a loop or switch
	--	5	continue	repeats the loop (abnormal)
	--	6	goto
	--	7	back		back edge (per standard)
	--	8	case		switch dispatch to a case or default
	--	9	fallthrough	case into the next case
	--	10	return		to the function exit
	flags		INTEGER NOT NULL DEFAULT 0,

	origin_id	INTEGER NOT NULL REFERENCES basic_blocks(id),
	dest_id		INTEGER NOT NULL REFERENCES basic_blocks(id)
) STRICT;
CREATE INDEX "cfg_edges_origin" ON "cfg_edges" (origin_id);
CREATE INDEX "cfg_edges_dest" ON "cfg_edges" (dest_id);

-- Call sites; the callee is named by USR since it is usually in another TU
----------------------------------------
DROP TABLE IF EXISTS "calls";
----------------------------------------
CREATE TABLE "calls" (
	id		INTEGER PRIMARY KEY,
	origin_id	INTEGER NOT NULL REFERENCES basic_blocks(id),
	node_id		INTEGER NOT NULL REFERENCES trees(id),
	caller_func_id	INTEGER NOT NULL REFERENCES functions(id),
	-- NULL for calls through a pointer
	callee_usr	TEXT,
	callee_name	TEXT
) STRICT;
CREATE INDEX "calls_callee" ON "calls" (callee_usr);
