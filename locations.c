#include<stdlib.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

////////////////////
// Extent of a source range in expansion locations
void get_extent(struct collector *coll, CXSourceRange range, struct extent *ext) {

	CXSourceLocation begin = clang_getRangeStart(range);
	CXSourceLocation end   = clang_getRangeEnd(range);

	CXFile		file, end_file;
	unsigned int	line, col, offset;

	clang_getExpansionLocation(begin, &file, &ext->begin_line, &ext->begin_col, &offset);
	ext->flags = 0;

	clang_getExpansionLocation(end, &end_file, &line, &col, &offset);
	ext->end_line = line;
	ext->end_col  = col;

	ext->file_id = file_id_for(coll, file);

	// A macro expansion's end can land on the macro name: keep the extent at least as long as its start
	if(end_file != file || ext->end_line < ext->begin_line || (ext->end_line == ext->begin_line && ext->end_col < ext->begin_col)) {
		ext->end_line = ext->begin_line;
		ext->end_col  = ext->begin_col;
	}

	return;
}

////////////////////
// A cursor comes from a macro when the token its extent starts at is in a macro definition (the macro's body)
// or a macro expansion (a macro argument); libclang's spelling location is the expansion location, so it can't tell
static int starts_in_macro(struct collector *coll, CXSourceRange range) {

	CXSourceLocation	begin = clang_getRangeStart(range);
	CXToken			*tokens;
	unsigned int		n_tokens;
	int			in_macro = 0;

	clang_tokenize(coll->tu, clang_getRange(begin, begin), &tokens, &n_tokens);

	if(n_tokens) {
		CXCursor cursors[n_tokens];
		clang_annotateTokens(coll->tu, tokens, n_tokens, cursors);
		enum CXCursorKind kind = clang_getCursorKind(cursors[0]);
		in_macro = kind == CXCursor_MacroDefinition || kind == CXCursor_MacroExpansion;
	}
	clang_disposeTokens(coll->tu, tokens, n_tokens);

	return in_macro;
}

////////////////////
// Cursor extent; flagged NODE_FROM_MACRO when it comes from a macro expansion
void get_cursor_extent(struct collector *coll, CXCursor cursor, struct extent *ext) {

	CXSourceRange range = clang_getCursorExtent(cursor);

	get_extent(coll, range, ext);
	if(starts_in_macro(coll, range))
		ext->flags |= NODE_FROM_MACRO;

	return;
}

////////////////////
// Grow an extent to cover another in the same file
void extent_join(struct extent *ext, const struct extent *add) {

	if(add->file_id != ext->file_id)
		return;

	if(add->begin_line < ext->begin_line || (add->begin_line == ext->begin_line && add->begin_col < ext->begin_col)) {
		ext->begin_line = add->begin_line;
		ext->begin_col  = add->begin_col;
	}
	if(add->end_line > ext->end_line || (add->end_line == ext->end_line && add->end_col > ext->end_col)) {
		ext->end_line = add->end_line;
		ext->end_col  = add->end_col;
	}
	ext->flags |= add->flags;

	return;
}
