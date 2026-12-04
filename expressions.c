#include<stdio.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

////////////////////
struct call_visit {
	struct collector	*coll;
	struct function_data	*fd;
	int			depth;
};

////////////////////
// The declaration a call's callee expression refers to, looked for through the wrappers around it (implicit
// casts, parentheses, * and &, table[i]); stops at the first child that is none of those, so a computed
// callee (a nested call, ?:, ...) has no referent and leaves the cursor null
static enum CXChildVisitResult callee_visitor(CXCursor cursor, CXCursor parent, CXClientData data) {

	enum CXCursorKind kind = clang_getCursorKind(cursor);

	if(kind == CXCursor_DeclRefExpr || kind == CXCursor_MemberRefExpr) {
		*(CXCursor *) data = clang_getCursorReferenced(cursor);
		return CXChildVisit_Break;
	}
	if(kind == CXCursor_UnexposedExpr || kind == CXCursor_ParenExpr ||
	   kind == CXCursor_UnaryOperator || kind == CXCursor_ArraySubscriptExpr)
		return CXChildVisit_Recurse;

	return CXChildVisit_Break;
}

////////////////////
// Symbol kind of a callee's declaration
// [Claude] no longer static: srg.c uses it for any referenced declaration
enum symbol_kind callee_kind(CXCursor callee) {

	switch(clang_getCursorKind(callee)) {
		case CXCursor_FunctionDecl:	return SK_function;
		case CXCursor_VarDecl:		return SK_variable;
		case CXCursor_ParmDecl:		return SK_parameter;
		case CXCursor_FieldDecl:	return SK_field;
		default:			return SK_other;
	}
}

////////////////////
// Call node with its callee, named by USR: a function for a direct call; for a call through a pointer, the
// variable, parameter or field it goes through; nothing for a computed call
static void add_call(struct collector *coll, struct function_data *fd, CXCursor cursor, int depth) {

	struct call_site call = { .node = NONE, .block = NONE, .kind = SK_other, .usr = NULL, .name = NULL };

	call.node = add_node(fd, coll, TK_call, cursor, depth);
	g_array_index(fd->nodes, struct node, call.node).bound_right = call.node;

	CXCursor callee = clang_getCursorReferenced(cursor);
	if(clang_Cursor_isNull(callee) || clang_getCursorKind(callee) != CXCursor_FunctionDecl) {
		callee = clang_getNullCursor();
		clang_visitChildren(cursor, &callee_visitor, &callee);
	}

	if(!clang_Cursor_isNull(callee)) {
		CXString cxusr  = clang_getCursorUSR(callee);
		CXString cxname = clang_getCursorSpelling(callee);
		const char *usr = clang_getCString(cxusr);

		if(usr && *usr) {
			call.kind = callee_kind(callee);
			call.usr  = g_strdup(usr);
			call.name = g_strdup(clang_getCString(cxname));
		}
		clang_disposeString(cxusr);
		clang_disposeString(cxname);
	}

	g_array_append_val(fd->calls, call);

	return;
}

////////////////////
static enum CXChildVisitResult call_visitor(CXCursor cursor, CXCursor parent, CXClientData data) {

	struct call_visit *visit = data;

	if(clang_getCursorKind(cursor) == CXCursor_CallExpr)
		add_call(visit->coll, visit->fd, cursor, visit->depth);

	return CXChildVisit_Recurse;
}

////////////////////
// Call nodes for every call inside a cursor, the cursor itself included; nested calls are siblings
void add_calls_within(struct collector *coll, struct function_data *fd, CXCursor cursor, int depth) {

	struct call_visit visit = { coll, fd, depth };

	if(clang_getCursorKind(cursor) == CXCursor_CallExpr)
		add_call(coll, fd, cursor, depth);

	clang_visitChildren(cursor, &call_visitor, &visit);

	return;
}

////////////////////
// Expression node: its extent only, with the calls inside it as children
// Returns the node index
long add_expression(struct collector *coll, struct function_data *fd, CXCursor cursor, int depth) {

	long idx = add_node(fd, coll, TK_expr, cursor, depth);

	add_calls_within(coll, fd, cursor, depth + 1);
	g_array_index(fd->nodes, struct node, idx).bound_right = fd->nodes->len - 1;

	return idx;
}
