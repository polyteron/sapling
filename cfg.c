#include<stdio.h>
#include<glib.h>
#include<clang-c/Index.h>

#include "sapling.h"

// Basic blocks and CFG edges of a function, built from its statement tree
//
// Conditions get blocks of their own (eval, loop_eval), so a condition's outcome is the out-edge taken:
// EDGE_BRANCH marks the true side, the false side has neither EDGE_BRANCH nor EDGE_REGULAR.
// Blocks with no predecessors are kept: code after a return, break or goto is unreachable but still has a block.
// Empty blocks that only pass control on are removed once the function is built.

////////////////////
struct cfg_ctx {
	struct function_data	*fd;

	long		break_to;
	long		continue_to;
	long		switch_eval;
	int		has_default;

	int		branch_depth;
	int		loop_depth;

	// label node -> block, gotos waiting for their label's block: (block, label node, goto node)
	GHashTable	*label_blocks;
	GArray		*gotos;
};

#define NODE(fd,n)	g_array_index((fd)->nodes, struct node, (n))
#define BLOCK(fd,n)	g_array_index((fd)->blocks, struct block, (n))

static long build(struct cfg_ctx *, long, long);

////////////////////
static long new_block(struct cfg_ctx *ctx, enum block_kind kind) {

	struct block block = {
		.kind		= kind,
		.branch_depth	= ctx->branch_depth,
		.loop_depth	= ctx->loop_depth,
		.first_node	= NONE,
		.last_node	= NONE,
		.has_extent	= 0
	};

	g_array_append_val(ctx->fd->blocks, block);

	return ctx->fd->blocks->len - 1;
}

////////////////////
static void add_edge(struct function_data *fd, long origin, long dest, unsigned int flags) {

	if(origin == NONE || dest == NONE)
		return;

	struct edge edge = { origin, dest, flags };
	g_array_append_val(fd->edges, edge);

	return;
}

////////////////////
static void block_extend(struct block *block, const struct extent *ext) {

	if(!block->has_extent) {
		block->ext = *ext;
		block->has_extent = 1;
	}
	else {
		extent_join(&block->ext, ext);
	}

	return;
}

////////////////////
// Put a statement or condition node in a block; the calls inside it belong to the block
static void append_node(struct cfg_ctx *ctx, long block_idx, long node_idx) {

	struct function_data	*fd = ctx->fd;
	struct block		*block = &BLOCK(fd, block_idx);
	struct node		*node = &NODE(fd, node_idx);

	if(block->first_node == NONE)
		block->first_node = node_idx;
	block->last_node = node_idx;
	block_extend(block, &node->ext);

	for(unsigned int i = 0; i < fd->calls->len; i++) {
		struct call_site *call = &g_array_index(fd->calls, struct call_site, i);
		if(call->block == NONE && call->node >= node_idx && call->node <= node->bound_right)
			call->block = block_idx;
	}

	return;
}

////////////////////
// A block to put code in: the current one, or a new unreachable one after a jump
static long ensure_block(struct cfg_ctx *ctx, long cur) {

	return cur != NONE ? cur : new_block(ctx, BK_normal);
}

////////////////////
// Block for a condition: the current block when it is still empty, otherwise a new one after it
static long eval_block(struct cfg_ctx *ctx, long cur, enum block_kind kind, unsigned int in_flags) {

	struct block *block = cur != NONE ? &BLOCK(ctx->fd, cur) : NULL;

	if(block && block->kind == BK_normal && block->first_node == NONE && !(in_flags & EDGE_LOOP)) {
		block->kind = kind;
		return cur;
	}

	long eval = new_block(ctx, kind);
	add_edge(ctx->fd, cur, eval, EDGE_REGULAR | in_flags);

	return eval;
}

////////////////////
// Direct children of a node in order, NONE past the last
static long first_child(struct function_data *fd, long idx) {

	return idx + 1 <= NODE(fd, idx).bound_right ? idx + 1 : NONE;
}

static long next_child(struct function_data *fd, long parent, long child) {

	long next = NODE(fd, child).bound_right + 1;

	return next <= NODE(fd, parent).bound_right ? next : NONE;
}

////////////////////
// The child of a node that isn't in one of its op slots: a loop or switch body, a case's statement
static long body_child(struct function_data *fd, long idx) {

	struct node *node = &NODE(fd, idx);
	long body = NONE;

	for(long child = first_child(fd, idx); child != NONE; child = next_child(fd, idx, child)) {
		if(child == node->op[0] || child == node->op[1] || child == node->op[2])
			continue;
		if(NODE(fd, child).kind == TK_call)
			continue;
		body = child;
	}

	return body;
}

////////////////////
static long build_if(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);

	long eval = eval_block(ctx, cur, BK_eval, 0);
	if(node.op[0] != NONE)
		append_node(ctx, eval, node.op[0]);

	ctx->branch_depth++;

	long then_block = new_block(ctx, BK_normal);
	add_edge(fd, eval, then_block, EDGE_BRANCH);
	long then_end = node.op[1] != NONE ? build(ctx, node.op[1], then_block) : then_block;

	long else_end = NONE;
	if(node.op[2] != NONE) {
		long else_block = new_block(ctx, BK_normal);
		add_edge(fd, eval, else_block, 0);
		else_end = build(ctx, node.op[2], else_block);
	}

	ctx->branch_depth--;

	long join = new_block(ctx, BK_normal);
	add_edge(fd, then_end, join, EDGE_REGULAR);
	if(node.op[2] != NONE)
		add_edge(fd, else_end, join, EDGE_REGULAR);
	else
		add_edge(fd, eval, join, 0);

	return join;
}

////////////////////
// Loop body with its break and continue targets
static long build_loop_body(struct cfg_ctx *ctx, long body, long block, long break_to, long continue_to) {

	long saved_break = ctx->break_to, saved_continue = ctx->continue_to;

	ctx->break_to = break_to;
	ctx->continue_to = continue_to;
	ctx->loop_depth++;

	long end = body != NONE ? build(ctx, body, block) : block;

	ctx->loop_depth--;
	ctx->break_to = saved_break;
	ctx->continue_to = saved_continue;

	return end;
}

////////////////////
static long build_while(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);

	long head = eval_block(ctx, cur, BK_loop_eval, EDGE_LOOP);
	if(node.op[0] != NONE)
		append_node(ctx, head, node.op[0]);

	long exit = new_block(ctx, BK_normal);

	ctx->loop_depth++;
	long body_block = new_block(ctx, BK_normal);
	ctx->loop_depth--;
	add_edge(fd, head, body_block, EDGE_BRANCH);

	long end = build_loop_body(ctx, body_child(fd, idx), body_block, exit, head);
	add_edge(fd, end, head, EDGE_REPEAT | EDGE_BACK);
	add_edge(fd, head, exit, 0);

	return exit;
}

////////////////////
static long build_do(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);

	ctx->loop_depth++;
	long body_block = new_block(ctx, BK_normal);
	long cond = new_block(ctx, BK_loop_eval);
	ctx->loop_depth--;
	long exit = new_block(ctx, BK_normal);

	add_edge(fd, cur, body_block, EDGE_REGULAR | EDGE_LOOP);

	long end = build_loop_body(ctx, body_child(fd, idx), body_block, exit, cond);
	add_edge(fd, end, cond, EDGE_REGULAR);

	if(node.op[0] != NONE)
		append_node(ctx, cond, node.op[0]);
	add_edge(fd, cond, body_block, EDGE_BRANCH | EDGE_REPEAT | EDGE_BACK);
	add_edge(fd, cond, exit, 0);

	return exit;
}

////////////////////
static long build_for(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);

	if(node.op[0] != NONE) {
		cur = ensure_block(ctx, cur);
		append_node(ctx, cur, node.op[0]);
	}

	long head = eval_block(ctx, cur, BK_loop_eval, EDGE_LOOP);
	long body = body_child(fd, idx);

	if(node.op[1] != NONE) {
		append_node(ctx, head, node.op[1]);
	}
	else {
		// No condition: the head is the for header itself, up to the body
		struct extent header = node.ext;
		if(body != NONE) {
			header.end_line = NODE(fd, body).ext.begin_line;
			header.end_col  = NODE(fd, body).ext.begin_col;
		}
		block_extend(&BLOCK(fd, head), &header);
	}

	ctx->loop_depth++;
	long body_block = new_block(ctx, BK_normal);
	long iter = new_block(ctx, BK_loop_iter);
	ctx->loop_depth--;
	long exit = new_block(ctx, BK_normal);

	if(node.op[2] != NONE)
		append_node(ctx, iter, node.op[2]);

	add_edge(fd, head, body_block, EDGE_BRANCH);

	long end = build_loop_body(ctx, body, body_block, exit, iter);
	add_edge(fd, end, iter, EDGE_REGULAR);
	add_edge(fd, iter, head, EDGE_REPEAT | EDGE_BACK);

	// for(;;) never takes the false side
	if(node.op[1] != NONE)
		add_edge(fd, head, exit, 0);

	return exit;
}

////////////////////
static long build_switch(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);

	long eval = eval_block(ctx, cur, BK_eval, 0);
	if(node.op[0] != NONE)
		append_node(ctx, eval, node.op[0]);

	long exit = new_block(ctx, BK_normal);

	long saved_break = ctx->break_to, saved_switch = ctx->switch_eval;
	int saved_default = ctx->has_default;

	ctx->break_to = exit;
	ctx->switch_eval = eval;
	ctx->has_default = 0;
	ctx->branch_depth++;

	// Code before the first case label is unreachable
	long body = body_child(fd, idx);
	long end = body != NONE ? build(ctx, body, NONE) : NONE;
	add_edge(fd, end, exit, EDGE_REGULAR);

	if(!ctx->has_default)
		add_edge(fd, eval, exit, 0);

	ctx->branch_depth--;
	ctx->break_to = saved_break;
	ctx->switch_eval = saved_switch;
	ctx->has_default = saved_default;

	return exit;
}

////////////////////
// case and default: dispatched from the switch's eval block, falling through from the code above
static long build_case(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		node = NODE(fd, idx);
	int			is_default = node.kind == TK_default;

	long block = new_block(ctx, is_default ? BK_default : BK_case);
	add_edge(fd, ctx->switch_eval, block, EDGE_CASE);
	add_edge(fd, cur, block, EDGE_FALLTHROUGH);
	if(is_default)
		ctx->has_default = 1;

	// The block starts at the label: from the case keyword through its value
	struct extent label = node.ext;
	long value = node.op[1] != NONE ? node.op[1] : node.op[0];
	if(value != NONE) {
		label.end_line = NODE(fd, value).ext.end_line;
		label.end_col  = NODE(fd, value).ext.end_col;
	}
	else {
		label.end_line = label.begin_line;
		label.end_col  = label.begin_col;
	}
	block_extend(&BLOCK(fd, block), &label);

	long body = body_child(fd, idx);

	return body != NONE ? build(ctx, body, block) : block;
}

////////////////////
// Block for a statement node; returns the block that continues after it, NONE when control doesn't continue
static long build(struct cfg_ctx *ctx, long idx, long cur) {

	struct function_data	*fd = ctx->fd;
	struct node		*node = &NODE(fd, idx);

	switch(node->kind) {

		case TK_block:
			for(long child = first_child(fd, idx); child != NONE; child = next_child(fd, idx, child))
				cur = build(ctx, child, cur);
			return cur;

		case TK_label: {
			long block = new_block(ctx, BK_normal);
			add_edge(fd, cur, block, EDGE_REGULAR);
			g_hash_table_insert(ctx->label_blocks, GINT_TO_POINTER(idx), GINT_TO_POINTER(block));

			long body = body_child(fd, idx);
			return body != NONE ? build(ctx, body, block) : block;
		}

		case TK_if:
			return build_if(ctx, idx, cur);

		case TK_while:
			return build_while(ctx, idx, cur);

		case TK_do:
			return build_do(ctx, idx, cur);

		case TK_for:
			return build_for(ctx, idx, cur);

		case TK_switch:
			return build_switch(ctx, idx, cur);

		case TK_case:
		case TK_case_range:
		case TK_default:
			return build_case(ctx, idx, cur);

		case TK_break:
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			add_edge(fd, cur, ctx->break_to, EDGE_BREAK);
			return NONE;

		case TK_continue:
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			add_edge(fd, cur, ctx->continue_to, EDGE_CONTINUE);
			return NONE;

		case TK_return:
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			if(BLOCK(fd, cur).kind == BK_normal)
				BLOCK(fd, cur).kind = BK_return;
			add_edge(fd, cur, fd->exit, EDGE_RETURN);
			return NONE;

		case TK_goto: {
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			long pending[3] = { cur, node->op[0], idx };
			g_array_append_vals(ctx->gotos, pending, 3);
			return NONE;
		}

		case TK_goto_ind:
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			return NONE;

		case TK_noop: {
			// Attributed statements hold a statement: build that, otherwise the noop is ordinary code
			long body = body_child(fd, idx);
			if(body != NONE && NODE(fd, body).kind != TK_expr)
				return build(ctx, body, cur);
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			return cur;
		}

		default:
			// decl, asm, expr
			cur = ensure_block(ctx, cur);
			append_node(ctx, cur, idx);
			return cur;
	}
}

////////////////////
// Remove empty pass-through blocks: no code, one regular out-edge
// The join blocks of an else-if ladder chain one after another, so paths would otherwise cross a run of them.
// Edges into a removed block go to where it led, keeping their own flags.
static void prune_empty_blocks(struct function_data *fd) {

	unsigned int	n_blocks = fd->blocks->len;
	long		forward[n_blocks];
	long		n_out[n_blocks];
	long		renumber[n_blocks];

	for(unsigned int i = 0; i < n_blocks; i++) {
		forward[i] = NONE;
		n_out[i] = 0;
	}
	for(unsigned int i = 0; i < fd->edges->len; i++)
		n_out[g_array_index(fd->edges, struct edge, i).origin]++;

	for(unsigned int i = 0; i < fd->edges->len; i++) {
		struct edge	*edge = &g_array_index(fd->edges, struct edge, i);
		struct block	*block = &BLOCK(fd, edge->origin);

		if(block->kind == BK_normal && block->first_node == NONE && !block->has_extent
		   && n_out[edge->origin] == 1 && edge->flags == EDGE_REGULAR && edge->dest != edge->origin)
			forward[edge->origin] = edge->dest;
	}

	// Follow chains of removed blocks to the block that stays; a cycle of empty blocks keeps its first
	for(unsigned int i = 0; i < n_blocks; i++) {
		long		to = forward[i];
		unsigned int	steps = 0;

		while(to != NONE && forward[to] != NONE && steps++ < n_blocks)
			to = forward[to];
		if(to == (long) i || steps >= n_blocks)
			to = NONE;
		forward[i] = to;
	}

	// Kept blocks in their original order
	GArray *kept = g_array_new(FALSE, FALSE, sizeof(struct block));
	for(unsigned int i = 0; i < n_blocks; i++) {
		if(forward[i] != NONE) {
			renumber[i] = NONE;
			continue;
		}
		renumber[i] = kept->len;
		g_array_append_val(kept, BLOCK(fd, i));
	}

	GArray *edges = g_array_new(FALSE, FALSE, sizeof(struct edge));
	for(unsigned int i = 0; i < fd->edges->len; i++) {
		struct edge edge = g_array_index(fd->edges, struct edge, i);

		if(forward[edge.origin] != NONE)
			continue;
		if(forward[edge.dest] != NONE)
			edge.dest = forward[edge.dest];

		edge.origin = renumber[edge.origin];
		edge.dest   = renumber[edge.dest];
		g_array_append_val(edges, edge);
	}

	for(unsigned int i = 0; i < fd->calls->len; i++) {
		struct call_site *call = &g_array_index(fd->calls, struct call_site, i);
		if(call->block != NONE)
			call->block = renumber[call->block];
	}
	fd->entry = renumber[fd->entry];
	fd->exit  = renumber[fd->exit];

	g_array_free(fd->blocks, TRUE);
	g_array_free(fd->edges, TRUE);
	fd->blocks = kept;
	fd->edges = edges;

	return;
}

////////////////////
// Blocks and edges for a function whose tree is built; entry and exit blocks have no code
void build_function_cfg(struct function_data *fd) {

	if(fd->nodes->len == 0)
		return;

	struct cfg_ctx ctx = {
		.fd		= fd,
		.break_to	= NONE,
		.continue_to	= NONE,
		.switch_eval	= NONE,
		.label_blocks	= g_hash_table_new(g_direct_hash, g_direct_equal),
		.gotos		= g_array_new(FALSE, FALSE, sizeof(long))
	};

	fd->entry = new_block(&ctx, BK_f_entry);
	fd->exit  = new_block(&ctx, BK_f_exit);

	long first = new_block(&ctx, BK_normal);
	add_edge(fd, fd->entry, first, EDGE_REGULAR);

	long end = build(&ctx, 0, first);
	add_edge(fd, end, fd->exit, EDGE_REGULAR);

	// A goto to a label above it is a back edge
	for(unsigned int i = 0; i < ctx.gotos->len; i += 3) {
		long from  = g_array_index(ctx.gotos, long, i);
		long label = g_array_index(ctx.gotos, long, i + 1);
		long jump  = g_array_index(ctx.gotos, long, i + 2);
		gpointer target;

		if(label != NONE && g_hash_table_lookup_extended(ctx.label_blocks, GINT_TO_POINTER(label), NULL, &target)) {
			int is_back = NODE(fd, label).ext.begin_line < NODE(fd, jump).ext.begin_line;
			add_edge(fd, from, GPOINTER_TO_INT(target), EDGE_GOTO | (is_back ? EDGE_BACK : 0));
		}
	}

	g_hash_table_destroy(ctx.label_blocks);
	g_array_free(ctx.gotos, TRUE);

	prune_empty_blocks(fd);

	return;
}
