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
// Call node with its callee, named by USR; calls through a pointer have no callee
static void add_call(struct collector *coll, struct function_data *fd, CXCursor cursor, int depth) {

	struct call_site call = { .node = NONE, .block = NONE, .usr = NULL, .name = NULL };

	call.node = add_node(fd, coll, TK_call, cursor, depth);
	g_array_index(fd->nodes, struct node, call.node).bound_right = call.node;

	CXCursor callee = clang_getCursorReferenced(cursor);
	if(!clang_Cursor_isNull(callee) && clang_getCursorKind(callee) == CXCursor_FunctionDecl) {
		CXString cxusr  = clang_getCursorUSR(callee);
		CXString cxname = clang_getCursorSpelling(callee);
		call.usr  = g_strdup(clang_getCString(cxusr));
		call.name = g_strdup(clang_getCString(cxname));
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
