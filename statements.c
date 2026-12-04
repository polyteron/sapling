#include<stdio.h>
#include<string.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

static long build_statement(struct collector *, struct function_data *, CXCursor, int);

////////////////////
// Append a node, returns its index; bound_right is set by the caller once the children are in
long add_node(struct function_data *fd, struct collector *coll, enum tree_kind kind, CXCursor cursor, int depth) {

	struct node node = {
		.kind		= kind,
		.op		= { NONE, NONE, NONE },
		.bound_right	= NONE,
		.depth		= depth,
		.cursor		= cursor
	};

	get_cursor_extent(coll, cursor, &node.ext);
	g_array_append_val(fd->nodes, node);

	return fd->nodes->len - 1;
}

////////////////////
static enum CXChildVisitResult children_visitor(CXCursor cursor, CXCursor parent, CXClientData data) {

	g_array_append_val((GArray *) data, cursor);

	return CXChildVisit_Continue;
}

////////////////////
// Direct children of a cursor, g_array_free() it
// [Claude] no longer static: srg.c uses it
GArray * cursor_children(CXCursor cursor) {

	GArray *children = g_array_new(FALSE, FALSE, sizeof(CXCursor));
	clang_visitChildren(cursor, &children_visitor, children);

	return children;
}

////////////////////
// File offset of a location after macro expansion
static unsigned int expansion_offset(CXSourceLocation location) {

	CXFile		file;
	unsigned int	line, col, offset;

	clang_getExpansionLocation(location, &file, &line, &col, &offset);

	return offset;
}

////////////////////
// for ( init ; cond ; incr ) body: which header part each child of a for statement is
// Children only exist for the parts that are present, so they are placed by the header's ';' and ')' tokens
// roles[i] is 0 init, 1 cond, 2 incr, 3 body
static void for_child_roles(struct collector *coll, CXCursor cursor, GArray *children, int *roles) {

	CXToken		*tokens;
	unsigned int	n_tokens;
	unsigned int	semi[2] = { 0, 0 }, rparen = 0;
	int		n_semi = 0, depth = 0, found = 0;

	clang_tokenize(coll->tu, clang_getCursorExtent(cursor), &tokens, &n_tokens);

	for(unsigned int i = 0; i < n_tokens && !found; i++) {
		if(clang_getTokenKind(tokens[i]) != CXToken_Punctuation)
			continue;

		CXString	cxspell = clang_getTokenSpelling(coll->tu, tokens[i]);
		const char	*spell  = clang_getCString(cxspell);

		if(!strcmp(spell, "(")) {
			depth++;
		}
		else if(!strcmp(spell, ")")) {
			if(--depth == 0) {
				rparen = expansion_offset(clang_getTokenLocation(coll->tu, tokens[i]));
				found = 1;
			}
		}
		else if(!strcmp(spell, ";") && depth == 1 && n_semi < 2) {
			semi[n_semi++] = expansion_offset(clang_getTokenLocation(coll->tu, tokens[i]));
		}

		clang_disposeString(cxspell);
	}
	clang_disposeTokens(coll->tu, tokens, n_tokens);

	for(unsigned int i = 0; i < children->len; i++) {
		CXCursor child = g_array_index(children, CXCursor, i);

		if(!found || n_semi < 2) {
			// Header not readable (macro-made for loop): the last child is the body, the rest are taken in order
			roles[i] = (i == children->len - 1) ? 3 : (int) i;
			continue;
		}

		unsigned int at = expansion_offset(clang_getRangeStart(clang_getCursorExtent(child)));
		if(at > rparen)
			roles[i] = 3;
		else if(at > semi[1])
			roles[i] = 2;
		else if(at > semi[0])
			roles[i] = 1;
		else
			roles[i] = 0;
	}

	return;
}

////////////////////
// Child statements of a node, each one a node at depth + 1
static void build_children(struct collector *coll, struct function_data *fd, GArray *children, unsigned int from, int depth) {

	for(unsigned int i = from; i < children->len; i++)
		build_statement(coll, fd, g_array_index(children, CXCursor, i), depth);

	return;
}

////////////////////
// Node for one statement and everything under it, returns the node index
//	if		op_a cond, op_b then, op_c else
//	for		op_a init, op_b cond, op_c incr; body by containment
//	while do switch	op_a cond; body by containment
//	case		op_a value, op_b range end (case_range)
//	goto		op_a label node, resolved after the function is walked
static long build_statement(struct collector *coll, struct function_data *fd, CXCursor cursor, int depth) {

	enum CXCursorKind	kind = clang_getCursorKind(cursor);
	GArray			*children = cursor_children(cursor);
	long			idx;

#define NODE(n)	g_array_index(fd->nodes, struct node, (n))
// Adding nodes can move the array, so the child is built before the slot is addressed
#define SET_OP(slot, child)	do { long op_ = (child); NODE(idx).op[slot] = op_; } while(0)

	switch(kind) {

		case CXCursor_CompoundStmt:
			idx = add_node(fd, coll, TK_block, cursor, depth);
			build_children(coll, fd, children, 0, depth + 1);
			break;

		case CXCursor_DeclStmt:
			idx = add_node(fd, coll, TK_decl, cursor, depth);
			add_calls_within(coll, fd, cursor, depth + 1);
			break;

		case CXCursor_NullStmt:
			idx = add_node(fd, coll, TK_noop, cursor, depth);
			break;

		case CXCursor_GCCAsmStmt:
		case CXCursor_MSAsmStmt:
			idx = add_node(fd, coll, TK_asm, cursor, depth);
			break;

		case CXCursor_LabelStmt:
			idx = add_node(fd, coll, TK_label, cursor, depth);
			build_children(coll, fd, children, 0, depth + 1);
			break;

		case CXCursor_CaseStmt:
			// case value: sub-statement, or case low ... high: sub-statement
			idx = add_node(fd, coll, children->len > 2 ? TK_case_range : TK_case, cursor, depth);
			if(children->len > 0)
				SET_OP(0, add_expression(coll, fd, g_array_index(children, CXCursor, 0), depth + 1));
			if(children->len > 2)
				SET_OP(1, add_expression(coll, fd, g_array_index(children, CXCursor, 1), depth + 1));
			if(children->len > 1)
				build_statement(coll, fd, g_array_index(children, CXCursor, children->len - 1), depth + 1);
			break;

		case CXCursor_DefaultStmt:
			idx = add_node(fd, coll, TK_default, cursor, depth);
			build_children(coll, fd, children, 0, depth + 1);
			break;

		case CXCursor_IfStmt:
			idx = add_node(fd, coll, TK_if, cursor, depth);
			if(children->len > 0)
				SET_OP(0, add_expression(coll, fd, g_array_index(children, CXCursor, 0), depth + 1));
			if(children->len > 1)
				SET_OP(1, build_statement(coll, fd, g_array_index(children, CXCursor, 1), depth + 1));
			if(children->len > 2)
				SET_OP(2, build_statement(coll, fd, g_array_index(children, CXCursor, 2), depth + 1));
			break;

		case CXCursor_SwitchStmt:
		case CXCursor_WhileStmt:
			idx = add_node(fd, coll, kind == CXCursor_SwitchStmt ? TK_switch : TK_while, cursor, depth);
			if(children->len > 0)
				SET_OP(0, add_expression(coll, fd, g_array_index(children, CXCursor, 0), depth + 1));
			build_children(coll, fd, children, 1, depth + 1);
			break;

		case CXCursor_DoStmt:
			idx = add_node(fd, coll, TK_do, cursor, depth);
			if(children->len > 0)
				build_statement(coll, fd, g_array_index(children, CXCursor, 0), depth + 1);
			if(children->len > 1)
				SET_OP(0, add_expression(coll, fd, g_array_index(children, CXCursor, 1), depth + 1));
			break;

		case CXCursor_ForStmt: {
			int roles[children->len + 1];

			idx = add_node(fd, coll, TK_for, cursor, depth);
			for_child_roles(coll, cursor, children, roles);

			for(unsigned int i = 0; i < children->len; i++) {
				CXCursor child = g_array_index(children, CXCursor, i);

				if(roles[i] == 3)
					build_statement(coll, fd, child, depth + 1);
				else if(clang_getCursorKind(child) == CXCursor_DeclStmt)
					SET_OP(roles[i], build_statement(coll, fd, child, depth + 1));
				else
					SET_OP(roles[i], add_expression(coll, fd, child, depth + 1));
			}
			break;
		}

		case CXCursor_GotoStmt:
			idx = add_node(fd, coll, TK_goto, cursor, depth);
			g_array_append_val(fd->gotos, idx);
			break;

		case CXCursor_IndirectGotoStmt:
			idx = add_node(fd, coll, TK_goto_ind, cursor, depth);
			add_calls_within(coll, fd, cursor, depth + 1);
			break;

		case CXCursor_ContinueStmt:
			idx = add_node(fd, coll, TK_continue, cursor, depth);
			break;

		case CXCursor_BreakStmt:
			idx = add_node(fd, coll, TK_break, cursor, depth);
			break;

		case CXCursor_ReturnStmt:
			idx = add_node(fd, coll, TK_return, cursor, depth);
			add_calls_within(coll, fd, cursor, depth + 1);
			break;

		default:
			if(clang_isExpression(kind)) {
				idx = add_expression(coll, fd, cursor, depth);
			}
			else if(kind == CXCursor_UnexposedStmt && children->len > 0 && clang_isStatement(clang_getCursorKind(g_array_index(children, CXCursor, children->len - 1)))) {
				// Attributed statements (e.g. fallthrough): a noop holding the statement
				idx = add_node(fd, coll, TK_noop, cursor, depth);
				build_children(coll, fd, children, 0, depth + 1);
			}
			else {
				idx = add_node(fd, coll, TK_noop, cursor, depth);
				add_calls_within(coll, fd, cursor, depth + 1);
			}
			break;
	}

	NODE(idx).bound_right = fd->nodes->len - 1;

#undef SET_OP
#undef NODE

	g_array_free(children, TRUE);

	return idx;
}

////////////////////
static enum CXChildVisitResult label_ref_visitor(CXCursor cursor, CXCursor parent, CXClientData data) {

	if(clang_getCursorKind(cursor) == CXCursor_LabelRef) {
		*(CXCursor *) data = clang_getCursorReferenced(cursor);
		return CXChildVisit_Break;
	}

	return CXChildVisit_Continue;
}

////////////////////
// Point each goto's op_a at its label's node
static void resolve_gotos(struct function_data *fd) {

	for(unsigned int i = 0; i < fd->gotos->len; i++) {
		long		goto_idx = g_array_index(fd->gotos, long, i);
		struct node	*node = &g_array_index(fd->nodes, struct node, goto_idx);
		CXCursor	label = clang_getCursorReferenced(node->cursor);

		// Older libclang only has the label through the goto's LabelRef child
		if(clang_Cursor_isNull(label) || clang_getCursorKind(label) != CXCursor_LabelStmt) {
			label = clang_getNullCursor();
			clang_visitChildren(node->cursor, &label_ref_visitor, &label);
		}
		if(clang_Cursor_isNull(label))
			continue;

		for(unsigned int j = 0; j < fd->nodes->len; j++) {
			struct node *target = &g_array_index(fd->nodes, struct node, j);
			if(target->kind == TK_label && clang_equalCursors(target->cursor, label)) {
				node->op[0] = j;
				break;
			}
		}
	}

	return;
}

////////////////////
// Tree for a function definition: the body's compound statement is the root (index 0)
void build_function_tree(struct collector *coll, struct function_data *fd) {

	GArray		*children = cursor_children(fd->cursor);
	CXCursor	body = clang_getNullCursor();

	for(unsigned int i = 0; i < children->len; i++) {
		CXCursor child = g_array_index(children, CXCursor, i);
		if(clang_getCursorKind(child) == CXCursor_CompoundStmt)
			body = child;
	}
	g_array_free(children, TRUE);

	if(clang_Cursor_isNull(body))
		return;

	build_statement(coll, fd, body, 0);
	resolve_gotos(fd);

	return;
}
