gb_internal TB_DataType cg_gpr_blob_dt(i64 size) {
	if (size <= 1) return TB_TYPE_I8;
	if (size == 2) return TB_TYPE_I16;
	if (size <= 4) return TB_TYPE_I32;
	GB_ASSERT(size <= 8);
	return TB_TYPE_I64;
}

gb_internal i64 cg_gpr_blob_capacity(i64 size) {
	if (size <= 1) return 1;
	if (size == 2) return 2;
	if (size <= 4) return 4;
	GB_ASSERT(size <= 8);
	return 8;
}

gb_internal TB_Node *cg_load_gpr_blob(cgProcedure *p, TB_Node *addr, i64 size, i64 align) {
	TB_DataType transport = cg_gpr_blob_dt(size);
	// NOTE(odin-tilde): zero-sized types (empty struct/array fields, e.g. in
	// flags.parse option structs) classify TB_PASSING_DIRECT with a dummy I8
	// transport — the callee stores one blob byte into its (clamped 1-byte)
	// local, so the caller must produce a real node, not a null blob.
	if (size == 0) {
		return tb_inst_uint(p->func, transport, 0);
	}
	switch (size) {
	case 1: case 2: case 4: case 8:
		return tb_inst_load(p->func, transport, addr, cast(TB_CharUnits)align, false);
	}
	// NOTE(odin-tilde): odd sizes (3, 5, 6, 7) must be composed from chunks
	// that never read past `size` — a direct transport-width load would
	// over-read the object (potentially past a page boundary).
	TB_Node *blob = nullptr;
	i64 offset = 0;
	i64 remaining = size;
	while (remaining > 0) {
		TB_DataType cdt;
		i64 csize;
		if (remaining >= 4)      { cdt = TB_TYPE_I32; csize = 4; }
		else if (remaining >= 2) { cdt = TB_TYPE_I16; csize = 2; }
		else                     { cdt = TB_TYPE_I8;  csize = 1; }
		TB_Node *chunk_addr = offset ? tb_inst_member_access(p->func, addr, offset) : addr;
		TB_Node *chunk = tb_inst_load(p->func, cdt, chunk_addr, 1, false);
		chunk = tb_inst_zxt(p->func, chunk, transport);
		if (offset) {
			chunk = tb_inst_shl(p->func, chunk, tb_inst_uint(p->func, transport, cast(u64)(offset*8)), TB_ARITHMATIC_NONE);
		}
		blob = blob ? tb_inst_or(p->func, blob, chunk) : chunk;
		offset += csize;
		remaining -= csize;
	}
	return blob;
}

gb_internal TB_FunctionPrototype *cg_procedure_type_as_prototype(cgModule *m, Type *type) {
	GB_ASSERT(is_type_proc(type));
	mutex_lock(&m->proc_proto_mutex);
	defer (mutex_unlock(&m->proc_proto_mutex));

	if (type->kind == Type_Named) {
		type = base_type(type);
	}
	TB_FunctionPrototype **found = map_get(&m->proc_proto_map, type);
	if (found) {
		return *found;
	}

	TB_DebugType *dbg = cg_debug_type_for_proc(m, type);
	if (getenv("TILDE_PROTO_DEBUG")) { fprintf(stderr, "[tilde] mkproto %s\n", type_to_string(type)); fflush(stderr); }
	TB_FunctionPrototype *proto = tb_prototype_from_dbg(m->mod, dbg);

	map_set(&m->proc_proto_map, type, proto);
	return proto;
}

gb_internal cgProcedure *cg_procedure_create(cgModule *m, Entity *entity, bool ignore_body) {
	GB_ASSERT(entity != nullptr);
	mutex_lock(&m->proc_create_mutex);
	defer (mutex_unlock(&m->proc_create_mutex));
	GB_ASSERT(entity->kind == Entity_Procedure);
	// A bodyless objc import is a message send, not a function we compile.
	bool objc_import = false;
	if (entity->Procedure.is_objc_impl_or_import && entity->decl_info != nullptr && entity->decl_info->proc_lit != nullptr) {
		ast_node(pl, ProcLit, entity->decl_info->proc_lit);
		objc_import = pl->body == nullptr;
	}
	if (!entity->Procedure.is_foreign && !objc_import) {
		if ((entity->flags & EntityFlag_ProcBodyChecked) == 0) {
			GB_PANIC("%.*s :: %s (was parapoly: %d %d)", LIT(entity->token.string), type_to_string(entity->type), is_type_polymorphic(entity->type, true), is_type_polymorphic(entity->type, false));
		}
	}

	String link_name = cg_get_entity_name(m, entity);

	cgProcedure *p = nullptr;
	{
		StringHashKey key = string_hash_string(link_name);
		cgValue found_val = {};
		bool found_any = false;
		rw_mutex_lock(&m->values_mutex);
		cgValue *found = string_map_get(&m->members, key);
		if (found != nullptr) {
			found_val = *found;
			found_any = true;
			cgProcedure **proc_found = string_map_get(&m->procedures, key);
			if (proc_found != nullptr) { p = *proc_found; }
		}
		rw_mutex_unlock(&m->values_mutex);
		if (found_any) {
			cg_add_entity(m, entity, found_val);
			GB_ASSERT(p != nullptr);
			if (!ignore_body && p->func != nullptr) {
				return nullptr;
			}
		}
	}

	if (p == nullptr) {
		p = gb_alloc_item(permanent_allocator(), cgProcedure);
	}

	p->module = m;
	p->entity = entity;
	p->name = link_name;

	DeclInfo *decl = entity->decl_info;

	ast_node(pl, ProcLit, decl->proc_lit);
	Type *pt = base_type(entity->type);
	GB_ASSERT(pt->kind == Type_Proc);

	p->type           = entity->type;
	p->type_expr      = decl->type_expr;
	p->body           = pl->body;
	p->inlining       = pl->inlining;
	p->is_foreign     = entity->Procedure.is_foreign;
	p->is_export      = entity->Procedure.is_export;
	p->is_entry_point = false;
	p->split_returns_index = -1;
	p->inline_stack = nullptr;
	p->inline_cost_used = 0;

	if (p->is_foreign) {
		cg_add_foreign_library_path(m, entity->Procedure.foreign_library);
	}

	gbAllocator a = heap_allocator();
	p->children.allocator      = a;

	p->defer_stack.allocator   = a;
	p->scope_stack.allocator   = a;
	p->context_stack.allocator = a;

	p->control_regions.allocator = a;
	p->branch_regions.allocator = a;
	p->var_undo = {};
	p->var_undo.allocator = a;

	map_init(&p->variable_map);
	map_init(&p->soa_values_map);

	TB_Linkage linkage = TB_LINKAGE_PRIVATE;
	if (p->is_export) {
		linkage = TB_LINKAGE_PUBLIC;
	} else if (p->is_foreign || ignore_body) {
		if (ignore_body) {
			linkage = TB_LINKAGE_PUBLIC;
		}
		p->symbol = cast(TB_Symbol *)tb_extern_create(m->mod, link_name.len, cast(char const *)link_name.text, TB_EXTERNAL_SO_LOCAL);
	}
	// PATCH(odin-tilde): honour @(linkage="...") like LLVM's
	// lb_set_linkage_from_entity_flags. A `strong` procedure is an external
	// symbol — without this it stayed private (nm shows 't', not 'T') and
	// `-build-mode:shared` / `dll` failed to link for every package:
	// base/runtime's `_odin_entry_point` is declared
	// @(link_name=..., linkage="strong") and the linker is told to call it
	// with -init. `internal` forces private even when exported. `weak` /
	// `link_once` have no TB linkage and are left as they were.
	if (entity->flags & EntityFlag_CustomLinkage_Strong) {
		linkage = TB_LINKAGE_PUBLIC;
	} else if (entity->flags & EntityFlag_CustomLinkage_Internal) {
		linkage = TB_LINKAGE_PRIVATE;
	}
	if (p->name == "main") {
		// TODO(bill): figure out when this should be public or not
		linkage = TB_LINKAGE_PUBLIC;
	}

	if (p->symbol == nullptr)  {
		p->func = tb_function_create(m->mod, link_name.len, cast(char const *)link_name.text, linkage);

		if (cg_tb_verbose_codegen) {
			fprintf(stderr, "[tilde] proto %.*s\n", LIT(link_name));
		}
		if (getenv("TILDE_PROTO_DEBUG")) { fprintf(stderr, "[tilde] mktype %.*s :: %s\n", LIT(link_name), type_to_string(p->type)); fflush(stderr); }
		p->debug_type = cg_debug_type_for_proc(m, p->type);
		p->proto = tb_prototype_from_dbg(m->mod, p->debug_type);

		p->symbol = cast(TB_Symbol *)p->func;
	}

	p->value = cg_value(p->symbol, p->type);

	cg_add_symbol(m, entity, p->symbol);
	cg_add_entity(m, entity, p->value);
	cg_add_member(m, p->name, p->value);
	cg_add_procedure_value(m, p);

	// Calls of this procedure are objc_msgSend. Give the symbol a body so
	// the function is not an empty TB graph if something takes its address.
	if (objc_import && p->func != nullptr && p->body == nullptr) {
		cg_procedure_begin(p);
		cg_procedure_end(p);
	}

	return p;
}

// PATCH(odin-tilde): build a fresh cgProcedure for `entity` reusing an
// already-reset TB_Function (see tb_function_reset_ir). Used by the RA
// bail retry: the original symbol stays valid for every call site and
// call patch, only the emitter state is rebuilt from scratch.
gb_internal cgProcedure *cg_procedure_recreate(cgModule *m, Entity *entity, TB_Function *reuse_func) {
	GB_ASSERT(entity != nullptr);
	GB_ASSERT(entity->kind == Entity_Procedure);
	GB_ASSERT(reuse_func != nullptr);

	String link_name = cg_get_entity_name(m, entity);

	cgProcedure *p = gb_alloc_item(permanent_allocator(), cgProcedure);
	p->module = m;
	p->entity = entity;
	p->name = link_name;

	DeclInfo *decl = entity->decl_info;
	ast_node(pl, ProcLit, decl->proc_lit);
	Type *pt = base_type(entity->type);
	GB_ASSERT(pt->kind == Type_Proc);

	p->type           = entity->type;
	p->type_expr      = decl->type_expr;
	p->body           = pl->body;
	p->inlining       = pl->inlining;
	p->is_foreign     = entity->Procedure.is_foreign;
	p->is_export      = entity->Procedure.is_export;
	p->is_entry_point = false;
	p->split_returns_index = -1;

	gbAllocator a = heap_allocator();
	p->children.allocator      = a;
	p->defer_stack.allocator   = a;
	p->scope_stack.allocator   = a;
	p->context_stack.allocator = a;
	p->control_regions.allocator = a;
	p->branch_regions.allocator = a;
	p->var_undo = {};
	p->var_undo.allocator = a;
	map_init(&p->variable_map);
	map_init(&p->soa_values_map);

	p->func  = reuse_func;
	p->debug_type = cg_debug_type_for_proc(m, p->type);
	p->proto = tb_prototype_from_dbg(m->mod, p->debug_type);
	p->symbol = cast(TB_Symbol *)reuse_func;
	p->value = cg_value(p->symbol, p->type);

	cg_add_symbol(m, entity, p->symbol);
	cg_add_entity(m, entity, p->value);
	cg_add_member(m, p->name, p->value);
	cg_add_procedure_value(m, p);

	return p;
}

gb_internal cgProcedure *cg_procedure_create_dummy(cgModule *m, String const &link_name, Type *type, TB_Linkage linkage) {
	auto *prev_found = string_map_get(&m->members, link_name);
	GB_ASSERT_MSG(prev_found == nullptr, "failed to create dummy procedure for: %.*s", LIT(link_name));

	cgProcedure *p = gb_alloc_item(permanent_allocator(), cgProcedure);

	p->module = m;
	p->name = link_name;

	p->type           = type;
	p->type_expr      = nullptr;
	p->body           = nullptr;
	p->tags           = 0;
	p->inlining       = ProcInlining_none;
	p->is_foreign     = false;
	p->is_export      = false;
	p->is_entry_point = false;
	p->split_returns_index = -1;

	gbAllocator a = heap_allocator();
	p->children.allocator      = a;

	p->defer_stack.allocator   = a;
	p->scope_stack.allocator   = a;
	p->context_stack.allocator = a;

	p->control_regions.allocator = a;
	p->branch_regions.allocator = a;
	p->var_undo = {};
	p->var_undo.allocator = a;

	map_init(&p->variable_map);
	map_init(&p->soa_values_map);

	// NOTE(new-tb): linkage must be fixed at creation time — TB's symbol hash
	// set keys PRIVATE symbols by pointer and PUBLIC ones by name, so mutating
	// linkage after interning corrupts the table (a resize can then visit the
	// symbol twice, emitting duplicate atoms and tripping ld's
	// "malformed atom files with duplicate names" assertion).
	p->func = tb_function_create(m->mod, link_name.len, cast(char const *)link_name.text, linkage);

	p->debug_type = cg_debug_type_for_proc(m, p->type);
	p->proto = tb_prototype_from_dbg(m->mod, p->debug_type);

	p->symbol = cast(TB_Symbol *)p->func;

	cgValue proc_value = cg_value(p->symbol, p->type);
	cg_add_member(m, p->name, proc_value);
	cg_add_procedure_value(m, p);

	return p;
}

gb_internal cgProcedure *cg_procedure_generate_anonymous(cgModule *m, Ast *expr, cgProcedure *parent) {
	expr = unparen_expr(expr);
	ast_node(pl, ProcLit, expr);

	mutex_lock(&m->anonymous_proc_lits_mutex);
	defer (mutex_unlock(&m->anonymous_proc_lits_mutex));

	cgProcedure **found = map_get(&m->anonymous_proc_lits_map, expr);
	if (found) {
		return *found;
	}

	TokenPos pos = ast_token(expr).pos;

	// NOTE(bill): Generate a new name
	// parent$count

	String name = cg_generated_name(m, parent, "anon");

	Type *type = type_of_expr(expr);

	GB_ASSERT(pl->decl->entity == nullptr);
	Token token = {};
	token.pos = ast_token(expr).pos;
	token.kind = Token_Ident;
	token.string = name;
	Entity *e = alloc_entity_procedure(nullptr, token, type, pl->tags);
	e->file = expr->file();

	// NOTE(bill): this is to prevent a race condition since these procedure literals can be created anywhere at any time
	e->decl_info = pl->decl;
	pl->decl->entity = e;
	e->flags |= EntityFlag_ProcBodyChecked;

	cgProcedure *p = cg_procedure_create(m, e);

	map_set(&m->anonymous_proc_lits_map, expr, p);

	if (parent != nullptr) {
		array_add(&parent->children, p);
	}

	cg_add_procedure_to_queue(p);
	return p;

}

gb_internal void cg_push_context_onto_stack_from_implicit_parameter(cgProcedure *p) {
	// NOTE(bill): Push context on to stack from implicit parameter
	GB_ASSERT(p->type->Proc.calling_convention == ProcCC_Odin);

	String name = str_lit("__.context_ptr");

	Entity *e = alloc_entity_param(nullptr, make_token_ident(name), t_context_ptr, false, false);
	e->flags |= EntityFlag_NoAlias;

	TB_Node *param_ptr = tb_inst_param(p->func, p->proto->param_count-1);
	cgValue local = cg_value(param_ptr, t_context_ptr);
	cgAddr addr = cg_addr(local);
	// NOTE(odin-tilde): the implicit context parameter must keep
	// cgAddr_Context kind (mirrors lb_push_context_onto_stack_from_implicit_parameter);
	// otherwise `context.x = v` stores bypass the copy-on-write
	// context machinery and clobber the caller-visible context
	// (inner scopes leaked writes to outer scopes).
	addr.kind = cgAddr_Context;
	cg_var_map_set(p, e, addr);


	cgContextData *cd = array_add_and_get(&p->context_stack);
	cd->ctx = addr;
	cd->scope_index = -1;
	cd->uses = +1; // make sure it has been used already
}

// A by-value aggregate arrives as a pointer to the caller's memory. Sharing
// that pointer is only valid when this body never writes the parameter and
// never lets a pointer into it escape. Unknown syntax keeps the copy.
static bool cg_indirect_param_written(Ast *e, Entity *param);

static bool cg_expr_rooted_at(Ast *e, Entity *param) {
	if (e == nullptr) return false;
	switch (e->kind) {
	case Ast_Ident:
		return e->Ident.entity == param;
	case Ast_ParenExpr:
		return cg_expr_rooted_at(e->ParenExpr.expr, param);
	case Ast_SelectorExpr:
		return cg_expr_rooted_at(e->SelectorExpr.expr, param);
	case Ast_IndexExpr:
		return cg_expr_rooted_at(e->IndexExpr.expr, param);
	case Ast_MatrixIndexExpr:
		return cg_expr_rooted_at(e->MatrixIndexExpr.expr, param);
	case Ast_DerefExpr:
		return cg_expr_rooted_at(e->DerefExpr.expr, param);
	case Ast_SliceExpr:
		return cg_expr_rooted_at(e->SliceExpr.expr, param);
	case Ast_TypeCast:
		return cg_expr_rooted_at(e->TypeCast.expr, param);
	case Ast_AutoCast:
		return cg_expr_rooted_at(e->AutoCast.expr, param);
	case Ast_TypeAssertion:
		return cg_expr_rooted_at(e->TypeAssertion.expr, param);
	case Ast_UnaryExpr:
		if (e->UnaryExpr.op.kind == Token_And) {
			return cg_expr_rooted_at(e->UnaryExpr.expr, param);
		}
		return false;
	default:
		return false;
	}
}

static bool cg_ast_list_written(Slice<Ast *> xs, Entity *param) {
	for (isize i = 0; i < xs.count; i++) {
		if (cg_indirect_param_written(xs[i], param)) return true;
	}
	return false;
}

static Type *cg_call_formal_type(AstCallExpr *ce, isize index) {
	Type *pt = type_of_expr(ce->proc);
	if (pt == nullptr) return nullptr;
	pt = base_type(pt);
	if (pt->kind != Type_Proc || pt->Proc.params == nullptr) return nullptr;
	auto const &vars = pt->Proc.params->Tuple.variables;
	if (pt->Proc.variadic && index >= pt->Proc.variadic_index) {
		if (pt->Proc.c_vararg) return nullptr;
		i32 vi = pt->Proc.variadic_index;
		if (vi < 0 || vi >= vars.count) return nullptr;
		Type *vt = vars[vi]->type;
		if (is_type_slice(vt)) return vt->Slice.elem;
		return nullptr;
	}
	if (index < 0 || index >= vars.count) return nullptr;
	return vars[index]->type;
}

static Ast *cg_call_arg_value(Ast *a) {
	if (a == nullptr) return nullptr;
	if (a->kind == Ast_FieldValue) return a->FieldValue.value;
	if (a->kind == Ast_Ellipsis) return a->Ellipsis.expr;
	return a;
}

static bool cg_type_is_plain(Type *t) {
	return t != nullptr && (is_type_numeric(t) || is_type_boolean(t) || is_type_enum(t) || is_type_bit_set(t));
}

static bool cg_type_aliases(Type *t) {
	if (t == nullptr) return true;
	t = base_type(t);
	if (t->kind == Type_Generic) return true;
	return is_type_pointer(t) || is_type_multi_pointer(t) || is_type_soa_pointer(t) ||
	       is_type_slice(t) || is_type_any(t) || is_type_dynamic_array(t) || is_type_array(t);
}

// True when an argument passes a pointer into the parameter rather than a copy.
static bool cg_call_forwards_param(AstCallExpr *ce, Entity *param) {
	bool shifted = false;
	for (isize i = 0; i < ce->args.count; i++) {
		Ast *raw = ce->args[i];
		if (raw != nullptr && (raw->kind == Ast_FieldValue || raw->kind == Ast_Ellipsis)) {
			shifted = true;
		}
	}
	for (isize i = 0; i < ce->args.count; i++) {
		Ast *a = cg_call_arg_value(ce->args[i]);
		if (!cg_expr_rooted_at(a, param)) continue;
		if (cg_type_is_plain(type_of_expr(a))) continue;
		if (shifted) return true;
		Type *formal = cg_call_formal_type(ce, i);
		if (cg_type_aliases(formal)) return true;
		if (cg_type_aliases(type_of_expr(a))) return true;
	}
	return false;
}

static bool cg_indirect_param_written(Ast *e, Entity *param) {
	if (e == nullptr || param == nullptr) return false;
	switch (e->kind) {
	case Ast_Ident:
	case Ast_Implicit:
	case Ast_Uninit:
	case Ast_BasicLit:
	case Ast_BasicDirective:
	case Ast_ImplicitSelectorExpr:
	case Ast_EmptyStmt:
	case Ast_BranchStmt:
	case Ast_Label:
	case Ast_BadStmt:
		return false;

	case Ast_UnaryExpr:
		if (e->UnaryExpr.op.kind == Token_And && cg_expr_rooted_at(e->UnaryExpr.expr, param)) {
			return true;
		}
		return cg_indirect_param_written(e->UnaryExpr.expr, param);
	case Ast_BinaryExpr:
		return cg_indirect_param_written(e->BinaryExpr.left, param) || cg_indirect_param_written(e->BinaryExpr.right, param);
	case Ast_ParenExpr:
		return cg_indirect_param_written(e->ParenExpr.expr, param);
	case Ast_SelectorExpr:
		return cg_indirect_param_written(e->SelectorExpr.expr, param);
	case Ast_IndexExpr:
		return cg_indirect_param_written(e->IndexExpr.expr, param) || cg_indirect_param_written(e->IndexExpr.index, param);
	case Ast_MatrixIndexExpr:
		return cg_indirect_param_written(e->MatrixIndexExpr.expr, param) ||
		       cg_indirect_param_written(e->MatrixIndexExpr.row_index, param) ||
		       cg_indirect_param_written(e->MatrixIndexExpr.column_index, param);
	case Ast_DerefExpr:
		return cg_indirect_param_written(e->DerefExpr.expr, param);
	case Ast_SliceExpr:
		if (cg_expr_rooted_at(e, param)) return true;
		return cg_indirect_param_written(e->SliceExpr.expr, param) ||
		       cg_indirect_param_written(e->SliceExpr.low, param) ||
		       cg_indirect_param_written(e->SliceExpr.high, param);
	case Ast_TypeCast:
		return cg_indirect_param_written(e->TypeCast.expr, param);
	case Ast_AutoCast:
		return cg_indirect_param_written(e->AutoCast.expr, param);
	case Ast_TypeAssertion:
		return cg_indirect_param_written(e->TypeAssertion.expr, param);
	case Ast_Ellipsis:
		if (cg_expr_rooted_at(e->Ellipsis.expr, param)) return true;
		return cg_indirect_param_written(e->Ellipsis.expr, param);
	case Ast_TagExpr:
		return cg_indirect_param_written(e->TagExpr.expr, param);
	case Ast_FieldValue:
		return cg_indirect_param_written(e->FieldValue.value, param);
	case Ast_EnumFieldValue:
		return cg_indirect_param_written(e->EnumFieldValue.value, param);
	case Ast_CompoundLit:
		return cg_ast_list_written(e->CompoundLit.elems, param);
	case Ast_CallExpr:
		if (cg_call_forwards_param(&e->CallExpr, param)) return true;
		return cg_indirect_param_written(e->CallExpr.proc, param) || cg_ast_list_written(e->CallExpr.args, param);
	case Ast_SelectorCallExpr:
		if (cg_expr_rooted_at(e->SelectorCallExpr.expr, param)) return true;
		return cg_indirect_param_written(e->SelectorCallExpr.expr, param) || cg_indirect_param_written(e->SelectorCallExpr.call, param);
	case Ast_TernaryIfExpr:
		return cg_indirect_param_written(e->TernaryIfExpr.x, param) || cg_indirect_param_written(e->TernaryIfExpr.cond, param) || cg_indirect_param_written(e->TernaryIfExpr.y, param);
	case Ast_TernaryWhenExpr:
		return cg_indirect_param_written(e->TernaryWhenExpr.x, param) || cg_indirect_param_written(e->TernaryWhenExpr.cond, param) || cg_indirect_param_written(e->TernaryWhenExpr.y, param);
	case Ast_OrElseExpr:
		return cg_indirect_param_written(e->OrElseExpr.x, param) || cg_indirect_param_written(e->OrElseExpr.y, param);
	case Ast_OrReturnExpr:
		return cg_indirect_param_written(e->OrReturnExpr.expr, param);
	case Ast_OrBranchExpr:
		return cg_indirect_param_written(e->OrBranchExpr.expr, param);
	case Ast_ProcLit:
	case Ast_InlineAsmExpr:
	case Ast_ProcGroup:
		return true;

	case Ast_ExprStmt:
		return cg_indirect_param_written(e->ExprStmt.expr, param);
	case Ast_AssignStmt:
		for (isize i = 0; i < e->AssignStmt.lhs.count; i++) {
			if (cg_expr_rooted_at(e->AssignStmt.lhs[i], param)) return true;
		}
		return cg_ast_list_written(e->AssignStmt.lhs, param) || cg_ast_list_written(e->AssignStmt.rhs, param);
	case Ast_BlockStmt:
		return cg_ast_list_written(e->BlockStmt.stmts, param);
	case Ast_IfStmt:
		return cg_indirect_param_written(e->IfStmt.init, param) || cg_indirect_param_written(e->IfStmt.cond, param) ||
		       cg_indirect_param_written(e->IfStmt.body, param) || cg_indirect_param_written(e->IfStmt.else_stmt, param);
	case Ast_WhenStmt:
		return cg_indirect_param_written(e->WhenStmt.cond, param) || cg_indirect_param_written(e->WhenStmt.body, param) ||
		       cg_indirect_param_written(e->WhenStmt.else_stmt, param);
	case Ast_ReturnStmt:
		return cg_ast_list_written(e->ReturnStmt.results, param);
	case Ast_ForStmt:
		return cg_indirect_param_written(e->ForStmt.init, param) || cg_indirect_param_written(e->ForStmt.cond, param) ||
		       cg_indirect_param_written(e->ForStmt.post, param) || cg_indirect_param_written(e->ForStmt.body, param);
	case Ast_RangeStmt:
		if (cg_expr_rooted_at(e->RangeStmt.expr, param)) return true;
		return cg_ast_list_written(e->RangeStmt.vals, param) || cg_indirect_param_written(e->RangeStmt.expr, param) ||
		       cg_indirect_param_written(e->RangeStmt.body, param);
	case Ast_UnrollRangeStmt:
		if (cg_expr_rooted_at(e->UnrollRangeStmt.expr, param)) return true;
		return cg_ast_list_written(e->UnrollRangeStmt.args, param) || cg_indirect_param_written(e->UnrollRangeStmt.expr, param) ||
		       cg_indirect_param_written(e->UnrollRangeStmt.body, param);
	case Ast_CaseClause:
		return cg_ast_list_written(e->CaseClause.list, param) || cg_ast_list_written(e->CaseClause.stmts, param);
	case Ast_SwitchStmt:
		return cg_indirect_param_written(e->SwitchStmt.init, param) || cg_indirect_param_written(e->SwitchStmt.tag, param) ||
		       cg_indirect_param_written(e->SwitchStmt.body, param);
	case Ast_TypeSwitchStmt:
		return cg_indirect_param_written(e->TypeSwitchStmt.tag, param) || cg_indirect_param_written(e->TypeSwitchStmt.body, param);
	case Ast_DeferStmt:
		return cg_indirect_param_written(e->DeferStmt.stmt, param);
	case Ast_UsingStmt:
		for (isize i = 0; i < e->UsingStmt.list.count; i++) {
			if (cg_expr_rooted_at(e->UsingStmt.list[i], param)) return true;
		}
		return cg_ast_list_written(e->UsingStmt.list, param);
	case Ast_ValueDecl:
		return cg_ast_list_written(e->ValueDecl.values, param);
	case Ast_ForeignBlockDecl:
		return cg_indirect_param_written(e->ForeignBlockDecl.body, param);

	default:
		return true;
	}
}

gb_internal void cg_procedure_begin(cgProcedure *p) {
	if (p == nullptr || p->func == nullptr) {
		return;
	}

	TB_ModuleSectionHandle section = tb_module_get_text(p->module->mod);

	// NOTE(new-tb): declaration-only procs (foreign, no Ast body) never reach
	// here (cg_procedure_generate filters them), while dummy procs (equal /
	// hasher helpers) have no Ast body but DO emit a manual body, so they
	// must enter a builder like everyone else.
	TB_GraphBuilder *g = tb_builder_enter(p->func, section, p->proto, nullptr);
	cg_tb_push_builder(p->func, g);


	DeclInfo *decl = decl_info_of_entity(p->entity);
	if (decl != nullptr) {
		for_array(i, decl->labels) {
			BlockLabel bl = decl->labels[i];
			cgBranchRegions bb = {bl.label, nullptr, nullptr};
			array_add(&p->branch_regions, bb);
		}
	}

	GB_ASSERT(p->type->kind == Type_Proc);
	TypeProc *pt = &p->type->Proc;
	bool is_odin_like_cc = is_calling_convention_odin(pt->calling_convention);
	int param_index = 0;
	int param_count = p->proto->param_count;

	if (pt->results) {
		Type *result_type = nullptr;
		if (is_odin_like_cc) {
			result_type = pt->results->Tuple.variables[pt->results->Tuple.variables.count-1]->type;
		} else {
			result_type = reduce_tuple_to_single_type(pt->results);
		}
		TB_DebugType *debug_type = cg_debug_type(p->module, result_type);
		TB_PassingRule rule = tb_get_passing_rule_from_dbg(p->module->mod, debug_type, true);
		if (!is_odin_like_cc && cg_sysv_abi_active() && cg_sysv_needs_split(result_type)) {
			// NOTE(odin-tilde): SysV splits <= 16-byte C-boundary composites
			// into register chunks; they are not indirect (see tilde_abi.cpp)
			rule = TB_PASSING_DIRECT;
		}
		if (rule == TB_PASSING_INDIRECT) {
			p->return_by_ptr = true;
			param_index++;
		}
	}

	if (pt->params != nullptr) for (Entity *e : pt->params->Tuple.variables) {
		if (e->kind != Entity_Variable) {
			continue;
		}

		GB_ASSERT_MSG(param_index < param_count, "%d < %d %.*s :: %s", param_index, param_count, LIT(p->name), type_to_string(p->type));

		TB_Node *param_ptr = nullptr;

		TB_CharUnits size  = cast(TB_CharUnits)type_size_of(e->type);
		TB_CharUnits align = cast(TB_CharUnits)type_align_of(e->type);
		TB_DebugType *debug_type = cg_debug_type(p->module, e->type);
		TB_PassingRule rule = tb_get_passing_rule_from_dbg(p->module->mod, debug_type, false);
		cgSysVClass sysv_sc = {};
		bool sysv_split = false;
		if (!is_odin_like_cc && cg_sysv_abi_active() && cg_sysv_needs_split(e->type, true)) {
			// NOTE(odin-tilde): SysV per-eightbyte register chunks (tilde_abi.cpp)
			sysv_sc = cg_sysv_classify(e->type, true);
			sysv_split = true;
			rule = TB_PASSING_DIRECT;
		}
		switch (rule) {
		case TB_PASSING_DIRECT: {
			if (sysv_split && (sysv_sc.n_chunks >= 2 || sysv_sc.stack)) {
				// several register chunks (e.g. complex128 in xmm0:xmm1, u128
				// in rdi:rsi, an a64 Vector3 HFA in s0-s2) or SysV stack
				// eightbytes: reassemble the aggregate in a callee-owned local
				param_ptr = tb_inst_local(p->func, gb_max(align_formula(size, 8), 16), align);
				for (int k = 0; k < sysv_sc.n_chunks; k++) {
					TB_Node *chunk = tb_inst_param(p->func, param_index++);
					TB_Node *dst = tb_inst_member_access(p->func, param_ptr, sysv_sc.offset[k]);
					tb_inst_store(p->func, chunk->dt, dst, chunk, 1, false);
				}
				break;
			}
			// NOTE(odin-tilde): a 1-chunk SSE aggregate (e.g. struct{float,float})
			// arrives as a single F32/F64 node; the plain store below preserves
			// its bits in the local.
			TB_Node *param = tb_inst_param(p->func, param_index++);
			// NOTE(odin-tilde): odd-sized aggregates (3, 5, 6, 7 bytes) arrive
			// as a transport-width integer blob (I32/I64); the local must be
			// big enough for the full blob width, not just the type size.
			TB_CharUnits local_size = size <= 8 ? cast(TB_CharUnits)cg_gpr_blob_capacity(size) : size;
			param_ptr = tb_inst_local(p->func, local_size, align);
			tb_inst_store(p->func, param->dt, param_ptr, param, align, false);
		} break;
		case TB_PASSING_INDIRECT: {
			// NOTE(odin-tilde): the caller passes a pointer to its own memory.
			// Copy into a local when this body writes the parameter or lets a
			// pointer into it escape. A body that only reads fields, and only
			// forwards the value to other by-value parameters, uses the
			// incoming pointer; each of those callees copies for itself.
			TB_Node *param = tb_inst_param(p->func, param_index++);
			bool share = p->body != nullptr && !cg_indirect_param_written(p->body, e);
			if (share) {
				param_ptr = param;
			} else {
				param_ptr = tb_inst_local(p->func, size, align);
				if (size > 0) {
					tb_inst_memcpy(p->func, param_ptr, param, tb_inst_uint(p->func, TB_TYPE_INT, size), align);
				}
			}
		} break;
		case TB_PASSING_IGNORE:
			continue;
		}

		GB_ASSERT(param_ptr->dt.type == TB_TAG_PTR);

		cgValue local = cg_value(param_ptr, alloc_type_pointer(e->type));

		if (e != nullptr && e->token.string.len > 0 && e->token.string != "_") {
			// NOTE(bill): for debugging purposes only
			String name = e->token.string;
			tb_function_attrib_variable(
				p->func,
				param_ptr,
				nullptr, // parent
				name.len, cast(char const *)name.text,
				debug_type
			);
		}
		cgAddr addr = cg_addr(local);
		if (e) {
			cg_var_map_set(p, e, addr);
		}
	}

	if (is_odin_like_cc) {
		p->split_returns_index = param_index;
	}

	if (pt->calling_convention == ProcCC_Odin) {
		cg_push_context_onto_stack_from_implicit_parameter(p);
	}

	if (pt->has_named_results) {
		auto const &results = pt->results->Tuple.variables;
		for_array(i, results) {
			Entity *e = results[i];
			GB_ASSERT(e->kind == Entity_Variable);

			if (e->token.string == "") {
				continue;
			}
			GB_ASSERT(!is_blank_ident(e->token));

			cgAddr res = cg_add_local(p, e->type, e, true);

			if (e->Variable.param_value.kind != ParameterValue_Invalid) {
				cgValue c = cg_handle_param_value(p, e->type, e->Variable.param_value, e->token.pos);
				cg_addr_store(p, res, c);
			}
		}
	}
}


extern "C" bool tb_opt__REGALLOC;
extern "C" bool tb_opt__REGSPLIT;
extern "C" bool tb_opt__PEEP;
extern "C" bool tb_opt__SLP;
extern "C" bool tb_opt_peeps_only(TB_Function *f, TB_Worklist *ws);

gb_internal WORKER_TASK_PROC(cg_procedure_compile_worker_proc) {
	cgProcedure *p = cast(cgProcedure *)data;

	// TEMP(debug): TILDE_SKIP="foo,bar" skips codegen for matching procs
	static gb_thread_local char const *skip_list = nullptr;
	static gb_thread_local bool skip_inited = false;
	if (!skip_inited) { skip_inited = true; skip_list = getenv("TILDE_SKIP"); }
	if (skip_list != nullptr) {
		char buf[4096];
		gb_strlcpy(buf, skip_list, gb_size_of(buf));
		for (char *tok = strtok(buf, ","); tok != nullptr; tok = strtok(nullptr, ",")) {
			if (strstr(cast(char const *)p->name.text, tok) != nullptr) {
				gb_printf_err("[tilde] SKIP %.*s\n", LIT(p->name));
				return 0;
			}
		}
	}

	// TEMP(debug): TILDE_RA_DEBUG=<substr> turns on TB's RA tracing for matching procs
	static gb_thread_local char const *ra_dbg_filter = nullptr;
	static gb_thread_local bool ra_dbg_inited = false;
	if (!ra_dbg_inited) { ra_dbg_inited = true; ra_dbg_filter = getenv("TILDE_RA_DEBUG"); }
	if (ra_dbg_filter != nullptr) {
		char namebuf[1024];
		isize nlen = gb_min(cast(isize)p->name.len, cast(isize)gb_size_of(namebuf)-1);
		gb_memmove(namebuf, p->name.text, nlen);
		namebuf[nlen] = 0;
		bool on = strstr(namebuf, ra_dbg_filter) != nullptr;
		tb_opt__REGALLOC = on;
		tb_opt__REGSPLIT = on;
	}
	// TEMP(debug): TILDE_PEEP_TRACE=1 turns on TB's peephole OPTLOG tracing
	static gb_thread_local bool peep_trace_inited = false;
	if (!peep_trace_inited) { peep_trace_inited = true; if (getenv("TILDE_PEEP_TRACE")) tb_opt__PEEP = true; }
	// TEMP(debug): TILDE_SLP_TRACE=1 turns on TB's SLP debug prints
	static gb_thread_local bool slp_trace_inited = false;
	if (!slp_trace_inited) { slp_trace_inited = true; if (getenv("TILDE_SLP_TRACE")) tb_opt__SLP = true; }

	// NOTE(new-tb): the old tb_pass_* driver is gone; optimization is
	// tb_opt(...) and machine-code emission is tb_codegen(...). We run the
	// peephole-only subset: local idioms (rotate recognition, etc.) and DCE,
	// without locals-to-SSA / loop opts / SLP (untested in this pipeline).
	TB_Worklist *ws = tb_worklist_alloc();
	defer (tb_worklist_free(ws));

	if (p->force_peeps_only) {
		tb__set_opt_stage_override(0);
	}
	// TEMP DIAG: TILDE_STAGE_FN=<substr> runs the full opt pipeline (env
	// TB_OPT_STAGE) only on procs whose name matches; everyone else is forced
	// to stage 0. Used to bisect which proc the stage>=1 miscompile lives in.
	static gb_thread_local char const *stage_fn_filter = nullptr;
	static gb_thread_local bool stage_fn_inited = false;
	static gb_thread_local char const *stage_fn_file = nullptr;
	static gb_thread_local bool stage_fn_file_inited = false;
	static gb_thread_local char *stage_fn_file_buf = nullptr;
	if (!stage_fn_inited) { stage_fn_inited = true; stage_fn_filter = getenv("TILDE_STAGE_FN"); }
	if (!stage_fn_file_inited) {
		stage_fn_file_inited = true;
		stage_fn_file = getenv("TILDE_STAGE_FN_FILE");
		if (stage_fn_file != nullptr) {
			FILE *f = fopen(stage_fn_file, "rb");
			if (f != nullptr) {
				fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
				stage_fn_file_buf = (char*)malloc(sz + 1);
				if (fread(stage_fn_file_buf, 1, sz, f) == (size_t)sz) { stage_fn_file_buf[sz] = 0; }
				else { free(stage_fn_file_buf); stage_fn_file_buf = nullptr; }
				fclose(f);
			}
		}
	}
	bool stage_filter_active = (stage_fn_filter != nullptr) || (stage_fn_file_buf != nullptr);
	// TEMP(debug): TILDE_OPT_EXCLUDE_FILE — denylist mirror of TILDE_STAGE_FN_FILE.
	// Matching procs are pinned to stage 0, everything else keeps full opt.
	// Bisect tool for layout-sensitive miscompiles (see PROGRESS 2026-11-22).
	static gb_thread_local char *opt_exclude_buf = nullptr;
	static gb_thread_local bool opt_exclude_inited = false;
	if (!opt_exclude_inited) {
		opt_exclude_inited = true;
		char const *xf = getenv("TILDE_OPT_EXCLUDE_FILE");
		if (xf != nullptr) {
			FILE *f = fopen(xf, "rb");
			if (f != nullptr) {
				fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
				opt_exclude_buf = (char*)malloc(sz + 1);
				if (fread(opt_exclude_buf, 1, sz, f) == (size_t)sz) { opt_exclude_buf[sz] = 0; }
				else { free(opt_exclude_buf); opt_exclude_buf = nullptr; }
				fclose(f);
			}
		}
	}
	bool opt_xexclude = false;
	if (opt_exclude_buf != nullptr && !stage_filter_active) {
		char namebuf[1024];
		isize nxlen = gb_min(cast(isize)p->name.len, cast(isize)gb_size_of(namebuf)-1);
		gb_memmove(namebuf, p->name.text, nxlen);
		namebuf[nxlen] = 0;
		for (char *lp = opt_exclude_buf; lp != nullptr && *lp != 0 && !opt_xexclude; ) {
			char *eol = strchr(lp, '\n');
			size_t llen = eol ? (size_t)(eol - lp) : strlen(lp);
			while (llen > 0 && (lp[llen-1] == '\r' || lp[llen-1] == ' ' || lp[llen-1] == '\t')) llen--;
			if (llen > 0 && lp[0] != '#') {
				char linebuf[512];
				size_t cplen = gb_min(llen, gb_size_of(linebuf)-1);
				gb_memmove(linebuf, lp, cplen);
				linebuf[cplen] = 0;
				if (strstr(namebuf, linebuf) != nullptr) opt_xexclude = true;
			}
			lp = eol ? eol + 1 : nullptr;
		}
		if (opt_xexclude) { tb__set_opt_stage_override(0); }
	}
	if (stage_filter_active) {
		char namebuf[1024];
		isize nlen2 = gb_min(cast(isize)p->name.len, cast(isize)gb_size_of(namebuf)-1);
		gb_memmove(namebuf, p->name.text, nlen2);
		namebuf[nlen2] = 0;
		bool match = false;
		if (stage_fn_filter != nullptr) {
			// a trailing '$' anchors the match at the end of the name (nested procs share prefixes)
			size_t flen = strlen(stage_fn_filter);
			if (flen > 0 && stage_fn_filter[flen-1] == '$') {
				size_t nl = strlen(namebuf);
				match = nl >= flen-1 && memcmp(namebuf + nl - (flen-1), stage_fn_filter, flen-1) == 0;
			} else if (strstr(namebuf, stage_fn_filter) != nullptr) {
				match = true;
			}
		}
		// TILDE_STAGE_FN_FILE: same semantics, one substring per line (# comments).
		// Non-destructive scan — the buffer is reused across procs and threads.
		for (char *lp = stage_fn_file_buf; lp != nullptr && *lp != 0 && !match; ) {
			char *eol = strchr(lp, '\n');
			size_t llen = eol ? (size_t)(eol - lp) : strlen(lp);
			while (llen > 0 && (lp[llen-1] == '\r' || lp[llen-1] == ' ' || lp[llen-1] == '\t')) llen--;
			if (llen > 0 && lp[0] != '#') {
				char linebuf[512];
				size_t cplen = gb_min(llen, gb_size_of(linebuf)-1);
				gb_memmove(linebuf, lp, cplen);
				linebuf[cplen] = 0;
				if (strstr(namebuf, linebuf) != nullptr) match = true;
			}
			lp = eol ? eol + 1 : nullptr;
		}
		if (!match) {
			tb__set_opt_stage_override(0);
		}
	}
	tb_opt_peeps_only(p->func, ws);
	if (p->force_peeps_only || stage_filter_active || opt_xexclude) {
		tb__set_opt_stage_override(-1);
	}

	bool emit_asm = false;
	static gb_thread_local char const *asm_filter = nullptr;
	static gb_thread_local bool asm_inited = false;
	if (!asm_inited) { asm_inited = true; asm_filter = getenv("TILDE_ASM"); }
	if (asm_filter != nullptr) {
		char namebuf[1024];
		isize nlen = gb_min(cast(isize)p->name.len, cast(isize)gb_size_of(namebuf)-1);
		gb_memmove(namebuf, p->name.text, nlen);
		namebuf[nlen] = 0;
		if (strstr(namebuf, asm_filter) != nullptr) {
			emit_asm = true;
		}
	}

	// emit ir
	static gb_thread_local char const *ir_filter = nullptr;
	static gb_thread_local bool ir_inited = false;
	if (!ir_inited) { ir_inited = true; ir_filter = getenv("TILDE_IR"); }
	if (ir_filter != nullptr) {
		char namebuf[1024];
		isize nlen = gb_min(cast(isize)p->name.len, cast(isize)gb_size_of(namebuf)-1);
		gb_memmove(namebuf, p->name.text, nlen);
		namebuf[nlen] = 0;
		if (strstr(namebuf, ir_filter) != nullptr) {
			tb_print(p->func);
			fprintf(stdout, "\n");
			fflush(stdout);
		}
	}

	// compile
	if (cg_tb_verbose_codegen) {
		gb_printf_err("[tilde] codegen %.*s\n", LIT(p->name));
	}

	// PATCH(odin-tilde): Rogers RA can livelock on a coalesced web pinned
	// across a call (see rogers_ra.c). We arm a per-thread bail handler so a
	// stuck allocation aborts instead of ICE-ing, then re-emit this function
	// at opt stage 0 (peeps-only, which compiles fine) via a fresh cgProcedure
	// that reuses the same TB symbol.
	jmp_buf ra_bail_jb;
	tb__ra_bail_push(&ra_bail_jb);
	if (setjmp(ra_bail_jb) != 0) {
		tb__ra_bail_pop();
		if (p->force_peeps_only) {
			gb_printf_err("[tilde] FATAL: RA bailed on peeps-only recompile of %.*s\n", LIT(p->name));
			abort();
		}
		gb_printf_err("[tilde] RA bail: recompiling %.*s with peeps-only\n", LIT(p->name));
		tb_function_reset_ir(p->func);
		cgProcedure *p2 = cg_procedure_recreate(p->module, p->entity, p->func);
		p2->force_peeps_only = true;
		cg_procedure_generate(p2);
		return 0;
	}
	// odin-tilde: RA 算法可用 TILDE_RA=briggs 切换（a64 上 rogers 对个别
	// 大函数（fmt@fmt_arg）不收敛时的逃生门；默认 rogers 与 x64 行为一致）
	static int ra_choice = -1;
	if (ra_choice < 0) {
		char const *e = gb_get_env("TILDE_RA", gb_heap_allocator());
		ra_choice = (e && e[0] == 'b') ? TB_RA_BRIGGS : TB_RA_ROGERS;
	}
	TB_FunctionOutput *output = tb_codegen(p->func, (TB_CodegenRA)ra_choice, ws, cg_arena(), emit_asm);
	tb__ra_bail_pop();
	if (emit_asm) {
		tb_output_print_asm(output, stdout);
		fprintf(stdout, "\n");
		fflush(stdout);
	}

	return 0;
}

gb_internal void cg_procedure_end(cgProcedure *p) {
	if (p == nullptr || p->func == nullptr) {
		return;
	}
	if (tb_inst_get_control(p->func)) {
		if (p->type->Proc.result_count == 0) {
			tb_inst_ret(p->func, 0, nullptr);
		} else {
			tb_inst_unreachable(p->func);
		}
	}

	// NOTE(new-tb): finish the graph builder for this body
	if (cg_tb_builder != nullptr && cg_tb_builder_func == p->func) {
		tb_builder_exit(cg_tb_builder);
	}
	cg_tb_pop_builder();

	if (p->module->do_threading) {
		thread_pool_add_task(cg_procedure_compile_worker_proc, p);
	} else {
		cg_procedure_compile_worker_proc(p);
	}
}

gb_internal void cg_procedure_generate(cgProcedure *p) {
	// PATCH(odin-tilde): a body whose TB function could not be created has no
	// builder to build into. tb_function_create answers NULL when the link
	// name is already taken — the checker reports "Non unique linking name"
	// for it (vendor/libc-shim on darwin), but code generation of a package
	// can start before those errors are printed, and the body then asked for
	// a builder outside any function (assertion in cg_tb_g). begin/end
	// already guard this; generate did not.
	if (p == nullptr || p->body == nullptr || p->func == nullptr) {
		return;
	}

	cg_procedure_begin(p);
	cg_build_stmt(p, p->body);
	cg_procedure_end(p);
}

gb_internal void cg_build_nested_proc(cgProcedure *p, AstProcLit *pd, Entity *e) {
	GB_ASSERT(pd->body != nullptr);
	cgModule *m = p->module;

	if ((e->min_dep_count.load(std::memory_order_relaxed) > 0) == false) {
		// NOTE(bill): Nothing depends upon it so doesn't need to be built
		return;
	}

	// NOTE(bill): Generate a new name
	// parent.name-guid
	String original_name = e->token.string;
	String pd_name = original_name;
	if (e->Procedure.link_name.len > 0) {
		pd_name = e->Procedure.link_name;
	}


	isize name_len = p->name.len + 1 + pd_name.len + 1 + 10 + 1;
	char *name_text = gb_alloc_array(permanent_allocator(), char, name_len);

	i32 guid = cast(i32)p->children.count;
	name_len = gb_snprintf(name_text, name_len, "%.*s" ABI_PKG_NAME_SEPARATOR "%.*s-%d", LIT(p->name), LIT(pd_name), guid);
	String name = make_string(cast(u8 *)name_text, name_len-1);

	e->Procedure.link_name = name;

	cgProcedure *nested_proc = cg_procedure_create(p->module, e);
	e->cg_procedure = nested_proc;

	cgValue value = nested_proc->value;

	cg_add_entity(m, e, value);
	array_add(&p->children, nested_proc);
	cg_add_procedure_to_queue(nested_proc);
}





gb_internal cgValue cg_find_procedure_value_from_entity(cgModule *m, Entity *e) {
	GB_ASSERT(is_type_proc(e->type));
	e = strip_entity_wrapping(e);
	GB_ASSERT(e != nullptr);
	GB_ASSERT(e->kind == Entity_Procedure);

	// PATCH(odin-tilde, 2026-12-29): keep the lookup + lazy create + recheck
	// atomic across parallel codegen threads.
	mutex_lock(&m->proc_create_mutex);
	defer (mutex_unlock(&m->proc_create_mutex));

	cgValue *found = nullptr;
	rw_mutex_shared_lock(&m->values_mutex);
	found = map_get(&m->values, e);
	rw_mutex_shared_unlock(&m->values_mutex);
	if (found) {
		GB_ASSERT(found->node != nullptr);
		return *found;
	}

	// NOTE(new-tb): mirror cg_find_symbol's lazy path — runtime helpers
	// (e.g. __dynamic_map_get) referenced from generated helper procs may
	// not be in the minimum dependency set; generate them on demand
	// instead of panicking.
	if (cgProcedure *lazy = cg_procedure_create(m, e)) {
		cg_add_procedure_to_queue(lazy);
		rw_mutex_shared_lock(&m->values_mutex);
		found = map_get(&m->values, e);
		rw_mutex_shared_unlock(&m->values_mutex);
		if (found) {
			GB_ASSERT(found->node != nullptr);
			return *found;
		}
	}

	GB_PANIC("Error in: %s, missing procedure %.*s\n", token_pos_to_string(e->token.pos), LIT(e->token.string));
	return {};
}



gb_internal cgValue cg_build_call_expr_internal(cgProcedure *p, Ast *expr);

// PATCH(odin-tilde): #force_inline procs are inlined at the AST level. The
// LLVM backend gets this for free from the alwaysinline attribute (even at
// -O0); tilde has no inliner, so core crypto/bit helpers (SHA256_F1-F4 & co)
// stayed real calls — one of the last measurable runtime gaps. This is a
// deliberately restricted v1: the callee must be a checked, non-foreign,
// contextless (no implicit context rebinding), monomorphic (no type/const
// params), non-variadic proc whose body is a single `return <exprs>;`.
// Param entities are bound to the evaluated argument values in the caller's
// entity map and the return expression is built in the caller's TB function.
gb_internal bool cg_try_build_force_inline_call(cgProcedure *p, Ast *expr, Entity *proc_entity, cgValue *out) {
	ast_node(ce, CallExpr, expr);

	if (proc_entity == nullptr || proc_entity->kind != Entity_Procedure) return false;
	if (proc_entity->Procedure.is_foreign) return false;
	if ((proc_entity->flags & EntityFlag_ProcBodyChecked) == 0) return false;

	DeclInfo *decl = decl_info_of_entity(proc_entity);
	if (decl == nullptr || decl->proc_lit == nullptr) return false;
	ast_node(pl, ProcLit, decl->proc_lit);
	if (pl->inlining != ProcInlining_inline) return false; // #force_inline

	TypeProc *pt = &base_type(proc_entity->type)->Proc;
	if (pt->calling_convention != ProcCC_Contextless) return false;
	if (pt->variadic || pt->c_vararg) return false;
	if (ce->ellipsis.pos.line != 0) return false;
	if (ce->split_args == nullptr || ce->split_args->named.count != 0) return false;

	if (pl->body == nullptr || pl->body->kind != Ast_BlockStmt) return false;
	AstBlockStmt *body = &pl->body->BlockStmt;
	if (body->stmts.count != 1) return false;
	Ast *stmt = body->stmts[0];
	if (stmt->kind != Ast_ReturnStmt) return false;
	AstReturnStmt *rs = &stmt->ReturnStmt;

	TEMPORARY_ALLOCATOR_GUARD();

	auto params = array_make<Entity *>(temporary_allocator(), 0, pt->param_count);
	if (pt->params) for (Entity *e : pt->params->Tuple.variables) {
		if (e->kind != Entity_Variable) return false; // type/const param: polymorphic, skip v1
		array_add(&params, e);
	}
	if (params.count != ce->args.count) return false;

	auto results = array_make<Entity *>(temporary_allocator(), 0, pt->result_count);
	if (pt->results) for (Entity *e : pt->results->Tuple.variables) {
		array_add(&results, e);
	}
	if (results.count != rs->results.count) return false;
	if (results.count < 1 || results.count > 2) return false;
	for (Entity *e : results) {
		// union result conversion is ambiguous for some sources and can hit
		// the "TODO: src -> union" panic in cg_emit_conv; keep v1 simple
		if (is_type_union(base_type(e->type))) return false;
	}
	if (getenv("TILDE_INLINE_DEBUG")) {
		String n = proc_entity->token.string;
		gb_printf_err("[tilde-inline] %.*s\n", cast(int)n.len, n.text);
		for (Entity *e : results) {
			gb_printf_err("[tilde-inline]   result type: %s\n", type_to_string(e->type));
		}
	}

	// evaluate args once, spill each into a fresh local, and bind the param
	// entities to their addresses (idents resolve to lvalues, exactly like
	// regular proc parameters)
	for_array(i, params) {
		cgValue a = cg_build_expr(p, ce->args[i]);
		a = cg_emit_conv(p, a, params[i]->type);
		a = cg_flatten_value(p, a);
		cgAddr addr = cg_add_local(p, params[i]->type, params[i], false);
		cg_addr_store(p, addr, a);
	}

	if (results.count == 1) {
		cgValue r = cg_build_expr(p, rs->results[0]);
		r = cg_emit_conv(p, r, results[0]->type);
		// NOTE(odin-tilde): conv of untyped nil -> enum goes through
		// cg_const_nil, which re-types the zero to the enum's *core* type
		// (e.g. i32). Downstream conversions (enum -> union) then see the
		// core type and panic. Re-type same-size values to the named type.
		if (r.kind == cgValue_Value && r.type != results[0]->type &&
		    type_size_of(r.type) == type_size_of(results[0]->type)) {
			r = cg_emit_transmute(p, r, results[0]->type);
		}
		*out = r;
	} else {
		cgValue r0 = cg_emit_conv(p, cg_build_expr(p, rs->results[0]), results[0]->type);
		cgValue r1 = cg_emit_conv(p, cg_build_expr(p, rs->results[1]), results[1]->type);
		// NOTE(odin-tilde): conv of untyped nil -> enum goes through
		// cg_const_nil, which re-types the zero to the enum's *core* type
		// (e.g. i32). Downstream conversions (enum -> union) then see the
		// core type and panic. Re-type same-size values to the named type.
		if (r0.kind == cgValue_Value && r0.type != results[0]->type &&
		    type_size_of(r0.type) == type_size_of(results[0]->type)) {
			r0 = cg_emit_transmute(p, r0, results[0]->type);
		}
		if (r1.kind == cgValue_Value && r1.type != results[1]->type &&
		    type_size_of(r1.type) == type_size_of(results[1]->type)) {
			r1 = cg_emit_transmute(p, r1, results[1]->type);
		}
		*out = cg_value_multi2(r0, r1, type_of_expr(expr));
	}
	return true;
}

// ------------------------------------------------------------------
// General inlining
//
// The LLVM backend gets small-proc inlining from its pipeline; TB has no
// inliner, so every helper that is not a v1 shape stayed a real call
// (core:simd.from_slice, per-row dequant helpers, ...) and CPU-bound code
// ran 3-4x behind LLVM. This builds a callee body at the AST level inside
// the caller's TB function: any control flow, several returns, defer,
// named results and the Odin calling convention's `context`.
//
//   - the callee shape is checked and its body costed once per entity
//     (cg_inline_body_cost); the cost is a weighted AST node count
//   - `return` in the body goes to cg_build_inline_return (tilde_stmt.cpp)
//   - a callee never appears twice in the frame chain (recursion); the
//     nesting depth and the total cost inlined into one proc are bounded
//
// TILDE_INLINE_MAX_NODES=<n> overrides the cost threshold (0 disables);
// #force_inline callees are not subject to the threshold.
// ------------------------------------------------------------------

enum : i32 {
	cgInline_Unsupported  = -1,
	cgInline_CostCap      = 1 << 24,
	cgInline_HasLoop      = 1 << 25, // flag OR-ed into the cached cost
	cgInline_CallCost     = 5,
	cgInline_LoopWeight   = 4,
	cgInline_UnrollWeight = 8,
	cgInline_MaxDepth     = 3,
	cgInline_ForceLimit   = 600,
	// hard cap on the caller's TB node count (see cg_try_build_inline_call)
	cgInline_NodeCap      = 8192,
};

gb_internal i32 cg_inline_scan_expr(Ast *e);
gb_internal i32 cg_inline_scan_stmt(Ast *s);

// costs sum; the has-a-loop flag (cgInline_HasLoop) is carried along
gb_internal i32 cg_inline_add(i32 a, i32 b) {
	if (a < 0 || b < 0) return cgInline_Unsupported;
	i32 loop = (a | b) & cgInline_HasLoop;
	a &= ~cgInline_HasLoop;
	b &= ~cgInline_HasLoop;
	i32 c = a + b;
	return loop | (c > cgInline_CostCap ? cgInline_CostCap : c);
}

gb_internal i32 cg_inline_scan_list(Slice<Ast *> const &list) {
	i32 cost = 0;
	for (Ast *a : list) {
		cost = cg_inline_add(cost, cg_inline_scan_expr(a));
	}
	return cost;
}

gb_internal i32 cg_inline_scan_array(Array<Ast *> const &list) {
	i32 cost = 0;
	for (Ast *a : list) {
		cost = cg_inline_add(cost, cg_inline_scan_expr(a));
	}
	return cost;
}

gb_internal i32 cg_inline_scan_stmts(Slice<Ast *> const &list) {
	i32 cost = 0;
	for (Ast *s : list) {
		cost = cg_inline_add(cost, cg_inline_scan_stmt(s));
	}
	return cost;
}

// a loop body is emitted once per iteration
gb_internal i32 cg_inline_loop_body(Ast *s, i32 weight) {
	i32 cost = cg_inline_scan_stmt(s);
	if (cost < 0) return cost;
	i32 loop = cost & cgInline_HasLoop;
	cost &= ~cgInline_HasLoop;
	if (cost > cgInline_CostCap / weight) cost = cgInline_CostCap;
	else cost *= weight;
	return loop | cost;
}

gb_internal i32 cg_inline_scan_expr(Ast *e) {
	if (e == nullptr) return 0;
	switch (e->kind) {
	case Ast_Ident: case Ast_Implicit: case Ast_Uninit: case Ast_BasicLit: case Ast_BasicDirective:
	case Ast_ImplicitSelectorExpr: case Ast_Label: case Ast_BadExpr: case Ast_BadStmt: case Ast_BadDecl:
		return 1;

	// a proc literal's nested procedure is created when its body is built
	// (cg_build_nested_proc) and an inlined body is built once per call site
	case Ast_ProcLit: case Ast_ProcGroup: case Ast_InlineAsmExpr: case Ast_ForeignBlockDecl:
		return cgInline_Unsupported;

	case_ast_node(x, Ellipsis, e);          return cg_inline_add(1, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, CompoundLit, e);       return cg_inline_add(1 + cg_inline_scan_expr(x->type) + cg_inline_scan_expr(x->tag), cg_inline_scan_list(x->elems)); case_end;
	case_ast_node(x, TagExpr, e);           return cg_inline_add(1, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, UnaryExpr, e);         return cg_inline_add(2, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, BinaryExpr, e);        return cg_inline_add(2 + cg_inline_scan_expr(x->left), cg_inline_scan_expr(x->right)); case_end;
	case_ast_node(x, ParenExpr, e);         return cg_inline_add(1, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, SelectorExpr, e);      return cg_inline_add(1 + cg_inline_scan_expr(x->expr), cg_inline_scan_expr(x->selector)); case_end;
	case_ast_node(x, SelectorCallExpr, e);  return cg_inline_add(1 + cg_inline_scan_expr(x->expr), cg_inline_scan_expr(x->call)); case_end;
	case_ast_node(x, IndexExpr, e);         return cg_inline_add(2 + cg_inline_scan_expr(x->expr), cg_inline_scan_expr(x->index)); case_end;
	case_ast_node(x, DerefExpr, e);         return cg_inline_add(2, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, SliceExpr, e);         return cg_inline_add(2 + cg_inline_scan_expr(x->expr) + cg_inline_scan_expr(x->low), cg_inline_scan_expr(x->high)); case_end;
	case_ast_node(x, CallExpr, e);          return cg_inline_add(cgInline_CallCost + cg_inline_scan_expr(x->proc), cg_inline_scan_list(x->args)); case_end;
	case_ast_node(x, FieldValue, e);        return cg_inline_add(cg_inline_scan_expr(x->field), cg_inline_scan_expr(x->value)); case_end;
	case_ast_node(x, EnumFieldValue, e);    return cg_inline_scan_expr(x->value); case_end;
	case_ast_node(x, TernaryIfExpr, e);     return cg_inline_add(1 + cg_inline_scan_expr(x->x) + cg_inline_scan_expr(x->cond), cg_inline_scan_expr(x->y)); case_end;
	case_ast_node(x, TernaryWhenExpr, e);   return cg_inline_add(1 + cg_inline_scan_expr(x->x) + cg_inline_scan_expr(x->cond), cg_inline_scan_expr(x->y)); case_end;
	case_ast_node(x, OrElseExpr, e);        return cg_inline_add(2 + cg_inline_scan_expr(x->x), cg_inline_scan_expr(x->y)); case_end;
	case_ast_node(x, OrReturnExpr, e);      return cg_inline_add(2, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, OrBranchExpr, e);      return cg_inline_add(2, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, TypeAssertion, e);     return cg_inline_add(2 + cg_inline_scan_expr(x->expr), cg_inline_scan_expr(x->type)); case_end;
	case_ast_node(x, TypeCast, e);          return cg_inline_add(1 + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, AutoCast, e);          return cg_inline_add(1, cg_inline_scan_expr(x->expr)); case_end;
	case_ast_node(x, MatrixIndexExpr, e);   return cg_inline_add(2 + cg_inline_scan_expr(x->expr) + cg_inline_scan_expr(x->row_index), cg_inline_scan_expr(x->column_index)); case_end;

	// type expressions (compound literal and cast types, typeid, ...)
	case_ast_node(x, TypeidType, e);        return cg_inline_add(1, cg_inline_scan_expr(x->specialization)); case_end;
	case_ast_node(x, HelperType, e);        return cg_inline_add(1, cg_inline_scan_expr(x->type)); case_end;
	case_ast_node(x, DistinctType, e);      return cg_inline_add(1, cg_inline_scan_expr(x->type)); case_end;
	case_ast_node(x, PolyType, e);          return cg_inline_add(1 + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->specialization)); case_end;
	case_ast_node(x, ProcType, e);          return cg_inline_add(1 + cg_inline_scan_expr(x->params), cg_inline_scan_expr(x->results)); case_end;
	case_ast_node(x, PointerType, e);       return cg_inline_add(1 + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->tag)); case_end;
	case_ast_node(x, RelativeType, e);      return cg_inline_add(1 + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->tag)); case_end;
	case_ast_node(x, MultiPointerType, e);  return cg_inline_add(1, cg_inline_scan_expr(x->type)); case_end;
	case_ast_node(x, ArrayType, e);         return cg_inline_add(1 + cg_inline_scan_expr(x->count) + cg_inline_scan_expr(x->elem), cg_inline_scan_expr(x->tag)); case_end;
	case_ast_node(x, DynamicArrayType, e);  return cg_inline_add(1 + cg_inline_scan_expr(x->elem), cg_inline_scan_expr(x->tag)); case_end;
	case_ast_node(x, FixedCapacityDynamicArrayType, e); return cg_inline_add(1 + cg_inline_scan_expr(x->capacity) + cg_inline_scan_expr(x->elem), cg_inline_scan_expr(x->tag)); case_end;
	case_ast_node(x, StructType, e);        return cg_inline_add(1 + cg_inline_scan_list(x->fields) + cg_inline_scan_expr(x->polymorphic_params) + cg_inline_scan_expr(x->align) + cg_inline_scan_expr(x->min_field_align) + cg_inline_scan_expr(x->max_field_align), cg_inline_scan_list(x->where_clauses)); case_end;
	case_ast_node(x, UnionType, e);         return cg_inline_add(1 + cg_inline_scan_list(x->variants) + cg_inline_scan_expr(x->polymorphic_params) + cg_inline_scan_expr(x->align), cg_inline_scan_list(x->where_clauses)); case_end;
	case_ast_node(x, EnumType, e);          return cg_inline_add(1 + cg_inline_scan_expr(x->base_type), cg_inline_scan_list(x->fields)); case_end;
	case_ast_node(x, BitSetType, e);        return cg_inline_add(1 + cg_inline_scan_expr(x->elem), cg_inline_scan_expr(x->underlying)); case_end;
	case_ast_node(x, BitFieldType, e);      return cg_inline_add(1 + cg_inline_scan_expr(x->backing_type), cg_inline_scan_list(x->fields)); case_end;
	case_ast_node(x, MapType, e);           return cg_inline_add(1 + cg_inline_scan_expr(x->count) + cg_inline_scan_expr(x->key), cg_inline_scan_expr(x->value)); case_end;
	case_ast_node(x, MatrixType, e);        return cg_inline_add(1 + cg_inline_scan_expr(x->row_count) + cg_inline_scan_expr(x->column_count), cg_inline_scan_expr(x->elem)); case_end;
	case_ast_node(x, Field, e);             return cg_inline_add(cg_inline_scan_list(x->names) + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->default_value)); case_end;
	case_ast_node(x, BitFieldField, e);     return cg_inline_add(cg_inline_scan_expr(x->name) + cg_inline_scan_expr(x->type), cg_inline_scan_expr(x->bit_size)); case_end;
	case_ast_node(x, FieldList, e);         return cg_inline_scan_list(x->list); case_end;
	case_ast_node(x, Attribute, e);         return cg_inline_scan_list(x->elems); case_end;

	default:
		return cg_inline_scan_stmt(e);
	}
}

gb_internal i32 cg_inline_scan_stmt(Ast *s) {
	if (s == nullptr) return 0;
	switch (s->kind) {
	case_ast_node(x, ExprStmt, s);       return cg_inline_scan_expr(x->expr); case_end;
	case_ast_node(x, AssignStmt, s);     return cg_inline_add(1 + cg_inline_scan_list(x->lhs), cg_inline_scan_list(x->rhs)); case_end;
	case_ast_node(x, BlockStmt, s);      return cg_inline_add(1, cg_inline_scan_stmts(x->stmts)); case_end;
	case_ast_node(x, IfStmt, s);         return cg_inline_add(1 + cg_inline_scan_stmt(x->init) + cg_inline_scan_expr(x->cond) + cg_inline_scan_stmt(x->body), cg_inline_scan_stmt(x->else_stmt)); case_end;
	case_ast_node(x, WhenStmt, s);       return cg_inline_add(cg_inline_scan_expr(x->cond) + cg_inline_scan_stmt(x->body), cg_inline_scan_stmt(x->else_stmt)); case_end;
	case_ast_node(x, ReturnStmt, s);     return cg_inline_add(1, cg_inline_scan_list(x->results)); case_end;
	case_ast_node(x, ForStmt, s);        return cg_inline_add(cgInline_HasLoop + 2 + cg_inline_scan_stmt(x->init) + cg_inline_scan_expr(x->cond) + cg_inline_scan_stmt(x->post), cg_inline_loop_body(x->body, cgInline_LoopWeight)); case_end;
	case_ast_node(x, RangeStmt, s);      return cg_inline_add(cgInline_HasLoop + 2 + cg_inline_scan_stmt(x->init) + cg_inline_scan_list(x->vals) + cg_inline_scan_expr(x->expr), cg_inline_loop_body(x->body, cgInline_LoopWeight)); case_end;
	case_ast_node(x, UnrollRangeStmt, s); return cg_inline_add(2 + cg_inline_scan_stmt(x->init) + cg_inline_scan_list(x->args) + cg_inline_scan_expr(x->val0) + cg_inline_scan_expr(x->val1) + cg_inline_scan_expr(x->expr), cg_inline_loop_body(x->body, cgInline_UnrollWeight)); case_end;
	case_ast_node(x, CaseClause, s);     return cg_inline_add(1 + cg_inline_scan_list(x->list), cg_inline_scan_stmts(x->stmts)); case_end;
	case_ast_node(x, SwitchStmt, s);     return cg_inline_add(2 + cg_inline_scan_stmt(x->init) + cg_inline_scan_expr(x->tag), cg_inline_loop_body(x->body, cgInline_LoopWeight)); case_end;
	case_ast_node(x, TypeSwitchStmt, s); return cg_inline_add(2 + cg_inline_scan_expr(x->tag), cg_inline_loop_body(x->body, cgInline_LoopWeight)); case_end;
	case_ast_node(x, DeferStmt, s);      return cg_inline_add(2, cg_inline_scan_stmt(x->stmt)); case_end;
	case_ast_node(x, ValueDecl, s);      return cg_inline_add(1 + cg_inline_scan_expr(x->type) + cg_inline_scan_list(x->values), cg_inline_scan_array(x->attributes)); case_end;
	case Ast_EmptyStmt: case Ast_BadStmt: case Ast_Label: case Ast_UsingStmt: case Ast_BranchStmt:
		return 1;
	}
	return cgInline_Unsupported;
}

// TILDE_INLINE_SKIP=<substr,substr...>: callees whose name contains one of
// the entries are never inlined (debugging/bisection aid).
// TILDE_INLINE_INTO=<substr>: only the procedures whose link name contains
// the entry receive inlined bodies (same aid, caller side).
gb_internal bool cg_inline_into_allowed(cgProcedure *p) {
	static char const *const into = getenv("TILDE_INLINE_INTO");
	if (into == nullptr) return true;
	char namebuf[1024];
	isize n = gb_min(p->name.len, cast(isize)gb_size_of(namebuf) - 1);
	gb_memmove(namebuf, p->name.text, n);
	namebuf[n] = 0;
	for (char const *q = into; *q != 0;) {
		char const *e = strchr(q, ',');
		isize len = e ? e - q : strlen(q);
		char entrybuf[256];
		if (len > 0 && len < cast(isize)gb_size_of(entrybuf)) {
			gb_memmove(entrybuf, q, len);
			entrybuf[len] = 0;
			if (strstr(namebuf, entrybuf) != nullptr) return true;
		}
		q = e ? e + 1 : q + len;
	}
	return false;
}

gb_internal bool cg_inline_skipped(Entity *proc_entity) {
	static char const *const skip = getenv("TILDE_INLINE_SKIP");
	if (skip == nullptr || proc_entity->token.string.len == 0) return false;
	char namebuf[256];
	isize n = gb_min(cast(isize)proc_entity->token.string.len, cast(isize)gb_size_of(namebuf));
	gb_memmove(namebuf, proc_entity->token.string.text, n);
	namebuf[n] = 0;
	for (char const *p = skip; *p != 0;) {
		char const *q = strchr(p, ',');
		isize len = q ? q - p : strlen(p);
		char entrybuf[256];
		if (len > 0 && len < cast(isize)gb_size_of(entrybuf)) {
			gb_memmove(entrybuf, p, len);
			entrybuf[len] = 0;
			bool hit;
			if (entrybuf[len-1] == '$') { // trailing $: exact name
				entrybuf[len-1] = 0;
				hit = strcmp(namebuf, entrybuf) == 0;
			} else {
				hit = strstr(namebuf, entrybuf) != nullptr;
			}
			if (hit) return true;
		}
		p = q ? q + 1 : p + len;
	}
	return false;
}

// the shape checks and the body cost of a candidate; cached per entity
// (bodies are read-only here, several procedures are built at once)
static BlockingMutex cg_inline_cache_mutex = {};
static bool cg_inline_cache_inited = false;
static PtrMap<Entity *, i32> cg_inline_cache = {};

gb_internal i32 cg_inline_scan_callee(Entity *proc_entity) {
	if (cg_inline_skipped(proc_entity)) return cgInline_Unsupported;
	if (proc_entity->kind != Entity_Procedure) return cgInline_Unsupported;
	if (proc_entity->Procedure.is_foreign) return cgInline_Unsupported;
	if (proc_entity->Procedure.is_objc_impl_or_import) return cgInline_Unsupported;
	if ((proc_entity->flags & EntityFlag_ProcBodyChecked) == 0) return cgInline_Unsupported;
	// its deferred procedure is registered next to the real call (below)
	if (entity_has_deferred_procedure(proc_entity)) return cgInline_Unsupported;

	DeclInfo *decl = decl_info_of_entity(proc_entity);
	if (decl == nullptr || decl->proc_lit == nullptr) return cgInline_Unsupported;
	ast_node(pl, ProcLit, decl->proc_lit);
	if (pl->inlining == ProcInlining_no_inline) return cgInline_Unsupported;
	if (pl->body == nullptr || pl->body->kind != Ast_BlockStmt) return cgInline_Unsupported;

	Type *pt = base_type(proc_entity->type);
	GB_ASSERT(pt->kind == Type_Proc);
	if (pt->Proc.calling_convention != ProcCC_Odin && pt->Proc.calling_convention != ProcCC_Contextless) return cgInline_Unsupported;
	if (pt->Proc.variadic || pt->Proc.c_vararg) return cgInline_Unsupported;
	if (pt->Proc.params) for (Entity *e : pt->Proc.params->Tuple.variables) {
		if (e->kind != Entity_Variable && e->kind != Entity_TypeName && e->kind != Entity_Constant) return cgInline_Unsupported;
	}
	if (pt->Proc.results) for (Entity *e : pt->Proc.results->Tuple.variables) {
		if (e->kind != Entity_Variable) return cgInline_Unsupported;
	}

	return cg_inline_add(1, cg_inline_scan_stmts(pl->body->BlockStmt.stmts));
}

// cgInline_Unsupported, else the body's cost | cgInline_HasLoop when it
// contains a loop (only a loop can keep control from reaching the end)
gb_internal i32 cg_inline_body_cost(Entity *proc_entity) {
	mutex_lock(&cg_inline_cache_mutex);
	if (!cg_inline_cache_inited) {
		map_init(&cg_inline_cache, 1 << 12);
		cg_inline_cache_inited = true;
	}
	i32 *found = map_get(&cg_inline_cache, proc_entity);
	i32 cost;
	if (found != nullptr) {
		cost = *found;
	} else {
		cost = cg_inline_scan_callee(proc_entity);
		map_set(&cg_inline_cache, proc_entity, cost);
	}
	mutex_unlock(&cg_inline_cache_mutex);
	return cost;
}

// cost a callee may have at depth 0, by optimization level; -o:none asks for
// none. TILDE_INLINE_MAX_NODES=<n> overrides it, an explicit 0 switches the
// general inliner off entirely (#force_inline included) for A/B runs.
//
// PATCH(odin-tilde, 2026-12-13): -o:speed uses the inliner again — with the
// node cap, the defer-context fix, the optimization_mode guard and the
// dead-value DCE, cbor 24/24 and math/big 5/5 compile in ~11s at threshold
// 600, the a64 probes are 47/47 and the tests/core sweep is 46/48 (only the
// known filepath/testing failures).
// The threshold-80 peep bug is fixed (Cuik: the short-circuit if-conversion
// fold now refuses to remove the outer else edge when the inner edge it keeps
// is already DEAD in the lattice), so -o:minimal/-o:size inline again.
gb_internal i32 cg_inline_threshold(void) {
	static i32 const threshold = [] {
		char const *env = getenv("TILDE_INLINE_MAX_NODES");
		if (env != nullptr) return atoi(env) == 0 ? -1 : atoi(env);
		switch (build_context.optimization_level) {
		case -1: return 0;    // -o:none (forced inlines only)
		// PATCH(odin-tilde, 2026-12-22): tune the inliner budget for compile
		// time/artifact size on small programs. sculta odin-cli with 600 took
		// 1.9s / 1.6 MB to compile (LLVM 1.3s / 225 KB); 100-120 cuts it to
		// ~1.0s / 0.68 MB with runtime unchanged on the CLI benchmarks. 0 is
		// NOT safe (-o:minimal with 0 segfaults core:image), 150/200 broke
		// core:nbio; 120 is the fastest validated speed budget (tiny_mnist
		// -o:speed classification 0.385s -> 0.336s vs 100).
		case 0:  return 80;   // -o:minimal
		case 1:  return 150;  // -o:size
		case 2:  return 120;  // -o:speed
		default: return 600;  // -o:aggressive
		}
	}();
	return threshold;
}

gb_internal bool cg_try_build_inline_call(cgProcedure *p, Ast *expr, Entity *proc_entity, cgValue *out) {
	ast_node(ce, CallExpr, expr);

	if (proc_entity == nullptr || proc_entity->kind != Entity_Procedure) return false;
	if (!cg_inline_into_allowed(p)) return false;
	if (ce->ellipsis.pos.line != 0) return false;
	if (ce->split_args == nullptr || ce->split_args->named.count != 0) return false;
	if (p->func == nullptr || cg_tb_dead(p->func)) return false;

	DeclInfo *decl = decl_info_of_entity(proc_entity);
	if (decl == nullptr || decl->proc_lit == nullptr) return false;
	ast_node(pl, ProcLit, decl->proc_lit);
	// PATCH(odin-tilde, 2026-12-13): @(optimization_mode="none") procedures are
	// the constant-time primitives (crypto/_subtle): the LLVM backend marks
	// them optnone+noinline. Leave them alone here too — inlining u64_eq into
	// the optimized P-256 double-scalar-multiply miscompiled ECDSA verify
	// (test_core_crypto.test_ecdsa: valid signatures rejected).
	if (proc_entity->Procedure.optimization_mode == ProcedureOptimizationMode_None) return false;
	// #force_inline / #force_no_inline on the call site count too
	if (ce->inlining == ProcInlining_no_inline) return false;
	bool force = pl->inlining == ProcInlining_inline || ce->inlining == ProcInlining_inline;

	i32 cached = cg_inline_body_cost(proc_entity);
	if (cached < 0) return false;
	i32 cost = cached & ~cgInline_HasLoop;
	bool has_loop = (cached & cgInline_HasLoop) != 0;

	isize depth = 0;
	bool recursive = false;
	// the procedure being built is the bottom of the chain (the outermost
	// frame's caller — p->entity itself is swapped inside frames): its own
	// body may not be spliced into itself (the frame would rebind its
	// parameter entities, and the rest of the body would read those). One
	// level of mutual recursion hides it from the frame walk alone:
	// karatsuba -> internal_int_mul -> karatsuba.
	Entity *top_entity = p->entity;
	for (cgInlineFrame *f = p->inline_stack; f != nullptr; f = f->prev) {
		if (f->entity == proc_entity) recursive = true;
		depth += 1;
		top_entity = f->outer_entity;
	}
	if (proc_entity == top_entity) return false;
	if (depth >= cgInline_MaxDepth) return false;

	i32 threshold = cg_inline_threshold();
	if (threshold < 0) return false;
	// deeper levels and fuller callers take progressively less
	i32 limit = force ? gb_max(threshold * 4, cgInline_ForceLimit) : threshold;
	// PATCH(odin-tilde, 2026-12-28): @(cold) callees are demoted unless #force_inline.
	if (!force && (proc_entity->flags & EntityFlag_Cold)) { limit /= 4; }
	// PATCH(odin-tilde, 2026-12-28): recursive callees get a slightly
	// higher depth budget so a one-level recursive helper (tiny_mnist g
	// cost 114) can be inlined inside its own body; non-recursive depth 1
	// keeps the old half-budget (larger non-recursive depth-1 inlining
	// regressed core:nbio). Deeper levels still halve.
	i32 depth_div = 1 + (recursive ? depth/2 : depth);
	if (limit <= 0 || cost > limit / depth_div) return false;
	if (p->inline_cost_used + cost > gb_max(limit * 24, 4000)) return false;
	// PATCH(odin-tilde, 2026-12-11): hard cap on the caller's IR size. The AST
	// cost budget is a poor proxy for TB size once loop/switch bodies are
	// inlined: past ~16k nodes the Rogers RA bails and the emitter produces
	// relocations the linker rejects (encoding_cbor at
	// TILDE_INLINE_MAX_NODES=600: r_symbolnum out of range). Stop inlining
	// into an already-large caller; normal functions stay far below this.
	static i32 const node_cap = [] {
		char const *nc = getenv("TILDE_INLINE_NODE_CAP");
		if (nc != nullptr && nc[0] != 0) return atoi(nc);
		return (i32)cgInline_NodeCap;
	}();
	if (node_cap > 0 && tb_function_node_count(p->func) > node_cap) return false;

	Type *callee_type = proc_entity->type;
	GB_ASSERT(base_type(callee_type)->kind == Type_Proc);
	TypeProc *pt = &base_type(callee_type)->Proc;
	Ast *body = pl->body;
	ast_node(bs, BlockStmt, body);

	Slice<Entity *> params  = pt->params  ? pt->params->Tuple.variables  : Slice<Entity *>{};
	Slice<Entity *> results = pt->results ? pt->results->Tuple.variables : Slice<Entity *>{};
	isize positional = ce->split_args->positional.count;
	if (positional > params.count) return false;

	// everything that can reject happens before a single node is emitted
	for_array(i, params) {
		Entity *e = params[i];
		if (e->kind != Entity_Variable) continue;
		if (i >= positional && e->Variable.param_value.kind == ParameterValue_Invalid) return false;
	}
	for_array(i, ce->split_args->positional) {
		Ast *arg = ce->split_args->positional[i];
		if (arg == nullptr || arg->kind == Ast_Ellipsis || arg->kind == Ast_FieldValue) return false;
		Type *at = type_of_expr(arg);
		if (at != nullptr && is_type_tuple(at)) return false;
	}

	TEMPORARY_ALLOCATOR_GUARD();

	if (getenv("TILDE_INLINE_DEBUG")) {
		gb_printf_err("[tilde-inline] %.*s (cost %d, depth %td) into %.*s\n",
		              LIT(proc_entity->token.string), cost, depth, LIT(p->name));
	}

	TB_Node *exit = cg_control_region(p, "inline_exit");
	if (has_loop) {
		// the body may never reach its end (a loop without exit): an
		// always-true branch keeps the merge label — and with it the
		// builder — alive, so the caller's expression can be finished.
		// The body must be the TAKEN side: TB folds a constant branch by
		// replacing the untaken side with its dead node, and a merge phi
		// whose inputs come from dead blocks trips mem2reg.
		TB_Node *entry = cg_control_region(p, "inline_body");
		TB_Node *zero = tb_inst_uint(p->func, TB_TYPE_I8, 0);
		cg_emit_if(p, cg_value(tb_inst_cmp_eq(p->func, zero, zero), t_bool), entry, exit);
		tb_inst_set_control(p->func, entry);
	}

	cgInlineFrame frame = {};
	frame.prev       = p->inline_stack;
	frame.entity     = proc_entity;
	frame.exit       = exit;
	frame.results    = slice_make<cgAddr>(temporary_allocator(), results.count);
	for_array(i, frame.results) frame.results[i] = {};
	frame.base_defer_count    = p->defer_stack.count;
	frame.base_branch_count   = p->branch_regions.count;
	frame.undo_base           = p->var_undo.count;
	frame.saved_type          = p->type;
	frame.saved_proto         = p->proto;
	frame.saved_split_returns_index = p->split_returns_index;
	frame.saved_return_by_ptr = p->return_by_ptr;
	isize base_control_count  = p->control_regions.count;
	Entity *saved_entity      = p->entity;
	frame.outer_entity        = saved_entity;

	// the arguments are the caller's: they are evaluated before the frame
	// swaps p->type (an `or_return` inside an argument returns from the
	// caller, and a default's #caller_location names the caller)
	TokenPos call_pos = ast_token(ce->proc).pos;
	auto arg_values = array_make<cgValue>(temporary_allocator(), params.count);
	for_array(i, params) {
		Entity *e = params[i];
		if (e->kind != Entity_Variable) continue;

		cgValue a = {};
		if (i < positional) {
			a = cg_build_expr(p, ce->split_args->positional[i]);
			a = cg_emit_conv(p, a, e->type);
		} else {
			a = cg_handle_param_value(p, e->type, e->Variable.param_value, call_pos);
		}
		arg_values[i] = cg_flatten_value(p, a);
	}

	// the callee's `context`: an Odin-CC callee gets the caller's current
	// one (scope_index -1 and uses 1 make its first store copy it, as the
	// implicit parameter does); a contextless callee starts without one
	cgAddr ctx = {};
	if (pt->calling_convention == ProcCC_Odin) {
		ctx = cg_find_or_generate_context_ptr(p);
		ctx.kind = cgAddr_Context;
	}
	frame.base_context_count = p->context_stack.count;
	cgContextData *cd = array_add_and_get(&p->context_stack);
	cd->ctx = ctx;
	cd->scope_index = -1;
	cd->uses = 1;

	p->inline_stack = &frame;
	p->type  = callee_type;
	p->proto = cg_procedure_type_as_prototype(p->module, callee_type);
	p->split_returns_index = -1;
	p->return_by_ptr = false;

	for_array(i, decl->labels) {
		BlockLabel bl = decl->labels[i];
		cgBranchRegions bb = {bl.label, nullptr, nullptr};
		array_add(&p->branch_regions, bb);
	}

	// a missing parameter's default is the caller's, at the call site, like
	// cg_build_call_expr_internal does it (#caller_location above all)
	bool is_odin_like_cc = is_calling_convention_odin(pt->calling_convention);
	for_array(i, params) {
		Entity *e = params[i];
		if (e->kind != Entity_Variable) continue;

		cgValue a = arg_values[i];

		TB_DebugType *dbg = cg_debug_type(p->module, e->type);
		TB_PassingRule rule = tb_get_passing_rule_from_dbg(p->module->mod, dbg, false);
		bool indirect = rule == TB_PASSING_INDIRECT;
		if (indirect && !is_odin_like_cc && cg_sysv_abi_active() && cg_sysv_needs_split(e->type, true)) {
			indirect = false;
		}

		if (indirect) {
			// by-reference aggregate, as cg_procedure_begin receives it: a
			// body that never writes it reads the caller's memory through
			// the incoming pointer, anything else gets a copy
			cgValue arg_ptr = cg_address_from_load_or_generate_local(p, a);
			if (!cg_indirect_param_written(body, e)) {
				cg_var_map_set(p, e, cg_addr(cg_value(arg_ptr.node, alloc_type_pointer(e->type))));
			} else {
				cgAddr addr = cg_add_local(p, e->type, e, false);
				isize size = type_size_of(e->type);
				if (size > 0) {
					tb_inst_memcpy(p->func, addr.addr.node, arg_ptr.node,
					               tb_inst_uint(p->func, TB_TYPE_INT, cast(u64)size), cast(TB_CharUnits)type_align_of(e->type));
				}
			}
		} else {
			cgAddr addr = cg_add_local(p, e->type, e, false);
			cg_addr_store(p, addr, a);
		}
	}

	p->entity = proc_entity; // the body (and result defaults) are the callee's

	// named results start zeroed (or at their default), like the prologue;
	// the frame's result slots are separate temporaries (see
	// cg_build_inline_return) and are zeroed too, like the split-return
	// temporaries of a real call: mem2reg gives a local that no path has
	// stored yet a phi with all-poison inputs at every merge it crosses, and
	// for slots that are only written when the body returns those phis were
	// built, folded and rebuilt every round (fmt@fmt_arg never settled).
	for_array(i, results) {
		Entity *e = results[i];
		cgAddr var = cg_add_local(p, e->type, e, pt->has_named_results);
		if (e->Variable.param_value.kind != ParameterValue_Invalid) {
			cgValue c = cg_handle_param_value(p, e->type, e->Variable.param_value, e->token.pos);
			cg_addr_store(p, var, c);
		}
		// The slot is zero-initialized: a result the body never assigns on
		// some path would otherwise be a never-defined local, and mem2reg
		// rebuilt a phi for it every round (fmt@fmt_arg never settled).
		frame.results[i] = cg_add_local(p, e->type, nullptr, true);
	}

	cg_scope_open(p, bs->scope);
	cg_build_stmt_list(p, bs->stmts);
	cg_scope_close(p, cgDeferExit_Default, nullptr);

	cg_emit_goto(p, exit);
	tb_inst_set_control(p->func, exit);

	p->inline_stack = frame.prev;
	p->type  = frame.saved_type;
	p->proto = frame.saved_proto;
	p->split_returns_index = frame.saved_split_returns_index;
	p->return_by_ptr = frame.saved_return_by_ptr;
	p->entity = saved_entity;
	p->branch_regions.count = frame.base_branch_count;
	p->control_regions.count = base_control_count;
	p->defer_stack.count = frame.base_defer_count;
	p->context_stack.count = frame.base_context_count;
	p->inline_cost_used += cost;
	cg_var_undo_rollback(p, frame.undo_base);

	*out = {};
	if (results.count == 1) {
		*out = cg_addr_load(p, frame.results[0]);
	} else if (results.count > 1) {
		auto values = slice_make<cgValue>(permanent_allocator(), results.count);
		for_array(i, results) {
			values[i] = cg_addr_load(p, frame.results[i]);
		}
		*out = cg_value_multi(values, pt->results);
	}
	return true;
}

gb_internal cgValue cg_build_call_expr(cgProcedure *p, Ast *expr) {
	expr = unparen_expr(expr);
	ast_node(ce, CallExpr, expr);

	cgValue res = cg_build_call_expr_internal(p, expr);

	if (ce->optional_ok_one) { // TODO(bill): Minor hack for #optional_ok procedures
		GB_ASSERT(res.kind == cgValue_Multi);
		GB_ASSERT(res.multi->values.count == 2);
		return res.multi->values[0];
	}
	return res;
}

gb_internal cgValue cg_emit_call(cgProcedure * p, cgValue value, Slice<cgValue> const &args) {
	if (value.kind == cgValue_Symbol) {
		value = cg_value(tb_inst_get_symbol_address(p->func, value.symbol), value.type);
	}
	GB_ASSERT(value.kind == cgValue_Value);
	TEMPORARY_ALLOCATOR_GUARD();

	TB_Module *m = p->module->mod;


	Type *type = base_type(value.type);
	GB_ASSERT(type->kind == Type_Proc);
	TypeProc *pt = &type->Proc;
	gb_unused(pt);

	TB_FunctionPrototype *proto = cg_procedure_type_as_prototype(p->module, type);
	TB_Node *target = value.node;

	// NOTE(odin-tilde): for c_vararg calls the individual vararg values are
	// appended after the fixed parameters, so the call can carry MORE params
	// than the prototype's formal count (which reserves exactly one slot for
	// the variadic entity). Size the param buffer for the actual arg count.
	isize params_capacity = proto->param_count;
	if (pt->c_vararg && pt->variadic) {
		// PATCH(odin-tilde): each vararg can expand to multiple ABI chunks
		// (complex128 -> 2, aggregates up to CG_SYSV_MAX_CHUNKS), so reserve
		// enough and narrow params.count to the final param_index below.
		params_capacity = proto->param_count + args.count * CG_SYSV_MAX_CHUNKS;
	}
	auto params = slice_make<TB_Node *>(temporary_allocator(), params_capacity);


	// NOTE(new-tb): works for both Win64 and SystemV; TB classifies passing
	// rules from the debug types (tb_get_passing_rule_from_dbg).

	bool is_odin_like_cc = is_calling_convention_odin(pt->calling_convention);

	bool return_is_indirect = false;
	cgSysVClass sysv_return_sc = {};
	bool sysv_return_split = false;

	Slice<Entity *> result_entities = {};
	Slice<Entity *> param_entities  = {};
	if (pt->results) {
		result_entities = pt->results->Tuple.variables;
	}
	if (pt->params) {
		param_entities = pt->params->Tuple.variables;
	}

	isize param_index = 0;
	if (pt->result_count != 0) {
		Type *return_type = nullptr;
		if (is_odin_like_cc) {
			return_type = result_entities[result_entities.count-1]->type;
		} else {
			return_type = reduce_tuple_to_single_type(pt->results);
		}
		TB_DebugType *dbg = cg_debug_type(p->module, return_type);
		TB_PassingRule rule = tb_get_passing_rule_from_dbg(m, dbg, true);
		if (!is_odin_like_cc && cg_sysv_abi_active() && cg_sysv_needs_split(return_type)) {
			// NOTE(odin-tilde): SysV per-eightbyte register chunks (tilde_abi.cpp)
			sysv_return_sc = cg_sysv_classify(return_type);
			sysv_return_split = true;
			rule = TB_PASSING_DIRECT;
		}
		if (rule == TB_PASSING_INDIRECT) {
			return_is_indirect = true;
			TB_CharUnits size = cast(TB_CharUnits)type_size_of(return_type);
			TB_CharUnits align = cast(TB_CharUnits)gb_max(type_align_of(return_type), 16);
			TB_Node *local = tb_inst_local(p->func, size, align);
			tb_inst_memzero(p->func, local, tb_inst_uint(p->func, TB_TYPE_INT, size), align);
			params[param_index++] = local;
		}
	}
	isize param_entity_index = 0;
	for_array(i, args) {
		Entity *param_entity = nullptr;
		do {
			param_entity = param_entities[param_entity_index++];
		} while (param_entity->kind != Entity_Variable);
		Type *param_type = param_entity->type;
		bool is_c_vararg_arg = false;
		if (pt->c_vararg && pt->variadic && param_entity_index-1 == pt->variadic_index) {
			// NOTE(odin-tilde): c varargs — the individual vararg values are
			// appended after the fixed parameters, so keep consuming the
			// variadic entity for all remaining args.
			GB_ASSERT(param_type->kind == Type_Slice);
			param_entity_index--;
			is_c_vararg_arg = true;
		}
		cgValue arg = args[i];
		if (is_c_vararg_arg) {
			// NOTE(odin-tilde): mirror lb_emit_c_vararg — do NOT conv the
			// value to the variadic slice's element type. Converting an int
			// to `any` would box it into a 16-byte aggregate that travels
			// INDIRECT (as a pointer), so the callee (e.g. posix.fcntl)
			// reads a pointer value instead of the int. Each vararg keeps
			// its own (defaulted) type with the C default argument
			// promotions applied (f16/f32 -> f64, small ints/bools -> i32,
			// bit_set -> its backing integer).
			Type *elem_type = param_type->Slice.elem;
			Type *t = arg.type;
			if (!is_type_any(elem_type)) {
				t = elem_type;
				arg = cg_emit_conv(p, arg, t);
			}
			Type *core = core_type(t);
			if (core->kind == Type_BitSet) {
				core = core_type(bit_set_to_int(core));
				arg = cg_emit_transmute(p, arg, core);
			}
			param_type = c_vararg_promote_type(core);
			arg = cg_emit_conv(p, arg, param_type);
		} else {
			arg = cg_emit_conv(p, arg, param_type);
		}
		arg = cg_flatten_value(p, arg);

		TB_Node *param = nullptr;

		TB_DebugType *dbg = cg_debug_type(p->module, param_type);
		TB_PassingRule rule = tb_get_passing_rule_from_dbg(m, dbg, false);
		cgSysVClass sysv_sc = {};
		bool sysv_split = false;
		if (!is_odin_like_cc && cg_sysv_abi_active() && cg_sysv_needs_split(param_type, true)) {
			// PATCH(odin-tilde): c_vararg aggregates follow the same C ABI
			// classification as named parameters (complex128 in a C vararg
			// must ride xmm0:xmm1, not a 16-byte aggregate).
			// NOTE(odin-tilde): SysV per-eightbyte register chunks (tilde_abi.cpp)
			sysv_sc = cg_sysv_classify(param_type, true);
			sysv_split = true;
			rule = TB_PASSING_DIRECT;
		}
		switch (rule) {
		case TB_PASSING_DIRECT: {
			if (sysv_split) {
				// emit one value per register chunk: SSE chunks are loaded
				// with a float dt (xmm transport), INTEGER chunks as an
				// integer blob (gpr transport); bits are preserved either way
				cgValue arg_ptr = cg_address_from_load_or_generate_local(p, arg);
				for (int k = 0; k < sysv_sc.n_chunks; k++) {
					TB_DataType cdt = cg_sysv_chunk_dt(sysv_sc, k);
					TB_Node *src = tb_inst_member_access(p->func, arg_ptr.node, sysv_sc.offset[k]);
					TB_Node *chunk = nullptr;
					if (!sysv_sc.sse[k] && cg_gpr_blob_capacity(sysv_sc.size[k]) != sysv_sc.size[k]) {
						chunk = cg_load_gpr_blob(p, src, sysv_sc.size[k], 1);
					} else {
						chunk = tb_inst_load(p->func, cdt, src, 1, false);
					}
					params[param_index++] = chunk;
				}
				continue;
			}
			if (arg.kind != cgValue_Value) {
				// NOTE(bill): small aggregates (<= 8 bytes on System-V)
				// are classified TB_PASSING_DIRECT and travel in a single
				// GPR as an integer blob, but aggregate rvalues live in
				// memory in this backend (cgValue_Addr), so load the blob
				// as an integer of the same size. The callee side stores
				// the parameter into a local with the same integer dt.
				// Odd sizes (3, 5, 6, 7) are composed from chunk loads that
				// never read past the object (see cg_load_gpr_blob).
				i64 sz = type_size_of(param_type);
				cgValue arg_ptr = cg_address_from_load_or_generate_local(p, arg);
				param = cg_load_gpr_blob(p, arg_ptr.node, sz, type_align_of(param_type));
			} else {
				param = arg.node;
			}
		} break;
		case TB_PASSING_INDIRECT:
			{
				cgValue arg_ptr = {};
				// indirect
				if (is_odin_like_cc) {
					arg_ptr = cg_address_from_load_or_generate_local(p, arg);
				} else {
					arg_ptr = cg_copy_value_to_ptr(p, arg, param_type, 16);
				}
				GB_ASSERT(arg_ptr.kind == cgValue_Value);
				param = arg_ptr.node;
			}
			break;
		case TB_PASSING_IGNORE:
			continue;
		}

		params[param_index++] = param;
	}

	// Split returns
	isize split_offset = -1;
	if (is_odin_like_cc) {
		split_offset = param_index;
		for (isize i = 0; i < pt->result_count-1; i++) {
			Type *result = result_entities[i]->type;
			TB_CharUnits size = cast(TB_CharUnits)type_size_of(result);
			TB_CharUnits align = cast(TB_CharUnits)gb_max(type_align_of(result), 16);
			TB_Node *local = tb_inst_local(p->func, size, align);
			// TODO(bill): Should this need to be zeroed any way?
			tb_inst_memzero(p->func, local, tb_inst_uint(p->func, TB_TYPE_INT, size), align);
			params[param_index++] = local;
		}
	}

	if (pt->calling_convention == ProcCC_Odin) {
		cgValue ctx_ptr = cg_find_or_generate_context_ptr(p).addr;
		GB_ASSERT(ctx_ptr.kind == cgValue_Value);
		params[param_index++] = ctx_ptr.node;
	}
	GB_ASSERT_MSG(param_index <= params.count, "%td vs %td\n %s %u %u",
	              param_index, params.count,
	              type_to_string(type),
	              proto->return_count,
	              proto->param_count);
	params.count = param_index;

	for (TB_Node *param : params) {
		GB_ASSERT(param != nullptr);
	}

	GB_ASSERT(target != nullptr);
	TB_MultiOutput multi_output = tb_inst_call(p->func, proto, target, params.count, params.data);
	gb_unused(multi_output);

	switch (pt->result_count) {
	case 0:
		return {};
	case 1:
		if (sysv_return_split && sysv_return_sc.n_chunks >= 2) {
			// NOTE(odin-tilde): several register chunks (e.g. complex128 in
			// xmm0:xmm1, an a64 Vector3 HFA in s0-s2); reassemble the
			// aggregate in a local
			GB_ASSERT(multi_output.count == sysv_return_sc.n_chunks);
			Type *rt = pt->results->Tuple.variables[0]->type;
			TB_CharUnits size  = cast(TB_CharUnits)type_size_of(rt);
			TB_CharUnits align = cast(TB_CharUnits)type_align_of(rt);
			TB_Node *addr = tb_inst_local(p->func, gb_max(size, 16), align);
			for (int k = 0; k < sysv_return_sc.n_chunks; k++) {
				TB_Node *chunk = multi_output.multiple[k];
				TB_Node *dst = tb_inst_member_access(p->func, addr, sysv_return_sc.offset[k]);
				tb_inst_store(p->func, chunk->dt, dst, chunk, 1, false);
			}
			return cg_lvalue_addr(addr, rt);
		}
		if (return_is_indirect) {
			return cg_lvalue_addr(params[0], pt->results->Tuple.variables[0]->type);
		} else {
			GB_ASSERT(multi_output.count == 1);
			TB_Node *node = multi_output.single;
			Type *rt = pt->results->Tuple.variables[0]->type;
			TB_DataType dt = cg_data_type(rt);
			if (node->dt.raw != dt.raw) {
				// NOTE(new-tb): small aggregates returned DIRECT come back as
				// an integer register blob (same as the split-return path
				// below); store it into a local to reconstruct the aggregate
				// so downstream sees the usual address-based rvalue. The
				// local must fit the transport-width blob (odd sizes round up).
				TB_CharUnits size  = cast(TB_CharUnits)type_size_of(rt);
				TB_CharUnits align = cast(TB_CharUnits)type_align_of(rt);
				TB_Node *addr = tb_inst_local(p->func, size <= 8 ? cast(TB_CharUnits)cg_gpr_blob_capacity(size) : size, align);
				tb_inst_store(p->func, node->dt, addr, node, align, false);
				return cg_lvalue_addr(addr, rt);
			}
			return cg_value(node, rt);
		}
	}

	cgValueMulti *multi = gb_alloc_item(permanent_allocator(), cgValueMulti);
	multi->values = slice_make<cgValue>(permanent_allocator(), pt->result_count);

	if (is_odin_like_cc) {
		GB_ASSERT(split_offset >= 0);
		for (isize i = 0; i < pt->result_count-1; i++) {
			multi->values[i] = cg_lvalue_addr(params[split_offset+i], result_entities[i]->type);
		}

		Type *end_type = result_entities[pt->result_count-1]->type;
		if (return_is_indirect) {
			multi->values[pt->result_count-1] = cg_lvalue_addr(params[0], end_type);
		} else {
			GB_ASSERT(multi_output.count == 1);
			TB_DataType dt = cg_data_type(end_type);
			TB_Node *res = multi_output.single;
			if (res->dt.raw != dt.raw) {
				// struct-like returns passed in registers
				TB_CharUnits size  = cast(TB_CharUnits)type_size_of(end_type);
				TB_CharUnits align = cast(TB_CharUnits)type_align_of(end_type);
				TB_Node *addr = tb_inst_local(p->func, size <= 8 ? cast(TB_CharUnits)cg_gpr_blob_capacity(size) : size, align);
				tb_inst_store(p->func, res->dt, addr, res, align, false);
				multi->values[pt->result_count-1] = cg_lvalue_addr(addr, end_type);
			} else {
				multi->values[pt->result_count-1] = cg_value(res, end_type);
			}
		}
	} else {
		TB_Node *the_tuple = {};
		if (return_is_indirect) {
			the_tuple = params[0];
		} else {
			GB_ASSERT(multi_output.count == 1);
			TB_Node *res = multi_output.single;

			// struct-like returns passed in registers
			TB_CharUnits size  = cast(TB_CharUnits)type_size_of(pt->results);
			TB_CharUnits align = cast(TB_CharUnits)type_align_of(pt->results);
			the_tuple = tb_inst_local(p->func, size, align);
			tb_inst_store(p->func, res->dt, the_tuple, res, align, false);
		}
		for (isize i = 0; i < pt->result_count; i++) {
			i64 offset = type_offset_of(pt->results, i, nullptr);
			TB_Node *ptr = tb_inst_member_access(p->func, the_tuple, offset);
			multi->values[i] = cg_lvalue_addr(ptr, result_entities[i]->type);
		}
	}

	return cg_value_multi(multi, pt->results);
}

gb_internal cgValue cg_emit_runtime_call(cgProcedure *p, char const *name, Slice<cgValue> const &args) {
	AstPackage *pkg = p->module->info->runtime_package;
	u32 hash = 0;
	InternedString interned = string_interner_insert(make_string_c(name), 0, &hash);
	Entity *e = scope_lookup_current(pkg->scope, interned, hash);
	cgValue value = cg_find_procedure_value_from_entity(p->module, e);
	return cg_emit_call(p, value, args);
}

gb_internal cgValue cg_handle_param_value(cgProcedure *p, Type *parameter_type, ParameterValue const &param_value, TokenPos const &pos) {
	switch (param_value.kind) {
	case ParameterValue_Constant:
		if (is_type_constant_type(parameter_type)) {
			auto res = cg_const_value(p, parameter_type, param_value.value);
			return res;
		} else {
			ExactValue ev = param_value.value;
			cgValue arg = {};
			Type *type = type_of_expr(param_value.original_ast_expr);
			if (type != nullptr) {
				arg = cg_const_value(p, type, ev);
			} else {
				arg = cg_const_value(p, parameter_type, param_value.value);
			}
			return cg_emit_conv(p, arg, parameter_type);
		}

	case ParameterValue_Nil:
		return cg_const_nil(p, parameter_type);
	case ParameterValue_Location:
		{
			String proc_name = {};
			if (p->entity != nullptr) {
				proc_name = p->entity->token.string;
			}
			return cg_emit_source_code_location_as_global(p, proc_name, pos);
		}
	case ParameterValue_Value:
		return cg_build_expr(p, param_value.ast_value);
	}
	return cg_const_nil(p, parameter_type);
}

gb_internal cgValue cg_build_call_expr_internal(cgProcedure *p, Ast *expr) {
	ast_node(ce, CallExpr, expr);

	TypeAndValue tv = type_and_value_of_expr(expr);

	TypeAndValue proc_tv = type_and_value_of_expr(ce->proc);
	AddressingMode proc_mode = proc_tv.mode;
	if (proc_mode == Addressing_Type) {
		GB_ASSERT(ce->args.count == 1);
		cgValue x = cg_build_expr(p, ce->args[0]);
		return cg_emit_conv(p, x, tv.type);
	}

	Ast *proc_expr = unparen_expr(ce->proc);
	if (proc_mode == Addressing_Builtin) {
		Entity *e = entity_of_node(proc_expr);
		BuiltinProcId id = BuiltinProc_Invalid;
		if (e != nullptr) {
			id = cast(BuiltinProcId)e->Builtin.id;
		} else {
			id = BuiltinProc_DIRECTIVE;
		}
		if (id == BuiltinProc___entry_point) {
			if (p->module->info->entry_point) {
				cgValue entry_point = cg_find_procedure_value_from_entity(p->module, p->module->info->entry_point);
				GB_ASSERT(entry_point.node != nullptr);
				cg_emit_call(p, entry_point, {});
			}
			return {};
		}

		return cg_build_builtin(p, id, expr);
	}

	// NOTE(bill): Regular call
	cgValue value = {};

	Entity *proc_entity = entity_of_node(proc_expr);
	if (proc_entity != nullptr) {
		if (proc_entity->flags & EntityFlag_Disabled) {
			GB_ASSERT(tv.type == nullptr);
			return {};
		}
	}

	// PATCH(odin-tilde): u128 arithmetic is not supported by this backend, so
	// math_bits.mul_u64 (which is defined via u128) is lowered directly to a
	// hardware widening multiply (TB_UMULPAIR -> RDX:RAX on x64).
	if (proc_entity != nullptr && proc_entity->kind == Entity_Procedure &&
	    proc_entity->pkg != nullptr && proc_entity->pkg->name == "math_bits" &&
	    proc_entity->token.string == "mul_u64" && ce->args.count == 2) {
		cgValue x = cg_flatten_value(p, cg_emit_conv(p, cg_build_expr(p, ce->args[0]), t_u64));
		cgValue y = cg_flatten_value(p, cg_emit_conv(p, cg_build_expr(p, ce->args[1]), t_u64));
		TB_Node *hi = nullptr;
		TB_Node *lo = tb_builder_umulpair(cg_tb_g(p->func), x.node, y.node, &hi);
		Type *res_type = type_of_expr(expr);
		GB_ASSERT(res_type->kind == Type_Tuple);
		GB_ASSERT(res_type->Tuple.variables.count == 2);
		return cg_value_multi2(cg_value(hi, t_u64), cg_value(lo, t_u64), res_type);
	}

	// PATCH(odin-tilde): core math's is_nan/is_inf/sqrt_f32 are plain procs,
	// so every NaN/Inf argument check inside atan2_f64 & co stays a
	// two-level call (is_nan_f64 -> classify_f64); sqrt_f32 is an outlined
	// wrapper around intrinsics.sqrt. LLVM inlines all of these down to
	// single compares/fsqrt. Lower the f32/f64 leaf forms to exactly what
	// an Odin source `x != x`, `x == inf` and intrinsics.sqrt produce.
	if (proc_entity != nullptr && proc_entity->kind == Entity_Procedure &&
	    proc_entity->pkg != nullptr && proc_entity->pkg->name == "math") {
		String math_leaf_name = proc_entity->token.string;
		bool is_nan_form  = math_leaf_name == "is_nan_f32"  || math_leaf_name == "is_nan_f64";
		bool is_inf_form  = math_leaf_name == "is_inf_f32"  || math_leaf_name == "is_inf_f64";
		bool is_sqrt_form = math_leaf_name == "sqrt_f32"    || math_leaf_name == "sqrt_f64";
		bool arg_count_ok = (is_nan_form && ce->args.count == 1) ||
		                    (is_inf_form && (ce->args.count == 1 || ce->args.count == 2)) ||
		                    (is_sqrt_form && ce->args.count == 1);
		if (arg_count_ok) {
			cgValue x = cg_flatten_value(p, cg_build_expr(p, ce->args[0]));
			Type *xt = base_type(x.type);
			if (is_type_float(xt) && (type_size_of(xt) == 4 || type_size_of(xt) == 8)) {
				if (is_sqrt_form) {
					return cg_value(tb_inst_fsqrt(p->func, x.node), x.type);
				}
				if (is_nan_form) {
					return cg_value(tb_inst_cmp_ne(p->func, x.node, x.node), t_bool);
				}
				i64 sign = 0; // is_inf's sign defaults to 0 (either infinity)
				if (ce->args.count == 2) {
					TypeAndValue sv = type_and_value_of_expr(ce->args[1]);
					if (sv.mode == Addressing_Constant && sv.value.kind == ExactValue_Integer) {
						sign = exact_value_to_i64(sv.value);
					}
				}
				bool f32_kind = type_size_of(xt) == 4;
				TB_Node *inf = f32_kind
					? tb_inst_float32(p->func, __builtin_inff())
					: tb_inst_float64(p->func, __builtin_inf());
				if (sign < 0) {
					inf = f32_kind
						? tb_inst_float32(p->func, -__builtin_inff())
						: tb_inst_float64(p->func, -__builtin_inf());
					return cg_value(tb_inst_cmp_eq(p->func, x.node, inf), t_bool);
				}
				if (sign > 0) {
					return cg_value(tb_inst_cmp_eq(p->func, x.node, inf), t_bool);
				}
				// is_inf(x, 0): fabs(x) == +inf. TB_FABS only has an a64
				// lowering (x64's node_constraint tb_todos on it — atomics/
				// rng_normal_probe failed to build); elsewhere expand to
				// the exact equivalent x == +inf || x == -inf.
				if (build_context.metrics.arch == TargetArch_arm64) {
					TB_Node *cand = tb_inst_fabs(p->func, x.node);
					return cg_value(tb_inst_cmp_eq(p->func, cand, inf), t_bool);
				}
				TB_Node *ninf = f32_kind
					? tb_inst_float32(p->func, -__builtin_inff())
					: tb_inst_float64(p->func, -__builtin_inf());
				TB_Node *pos = tb_inst_cmp_eq(p->func, x.node, inf);
				TB_Node *neg = tb_inst_cmp_eq(p->func, x.node, ninf);
				return cg_value(tb_inst_or(p->func, pos, neg), t_bool);
			}
		}
	}

	// Bodyless imports and @(objc_is_implementation) methods are message
	// sends. A method that has its own body on a non-implementation class
	// (the Foundation wrappers) stays a normal call.
	bool is_objc_call = proc_entity != nullptr && proc_entity->kind == Entity_Procedure &&
		proc_entity->Procedure.is_objc_impl_or_import;

	if (!is_objc_call) {
		cgValue inlined = {};
		if (cg_try_build_force_inline_call(p, expr, proc_entity, &inlined)) {
			return inlined;
		}
		if (cg_try_build_inline_call(p, expr, proc_entity, &inlined)) {
			return inlined;
		}
	}

	if (proc_expr->tav.mode == Addressing_Constant) {
		ExactValue v = proc_expr->tav.value;
		switch (v.kind) {
		case ExactValue_Integer:
			{
				u64 u = big_int_to_u64(&v.value_integer);
				cgValue x = cg_value(tb_inst_uint(p->func, TB_TYPE_PTR, u), t_rawptr);
				value = cg_emit_conv(p, x, proc_expr->tav.type);
				break;
			}
		case ExactValue_Pointer:
			{
				u64 u = cast(u64)v.value_pointer;
				cgValue x = cg_value(tb_inst_uint(p->func, TB_TYPE_PTR, u), t_rawptr);
				value = cg_emit_conv(p, x, proc_expr->tav.type);
				break;
			}
		}
	}

	if (is_objc_call) {
		// The callee is objc_msgSend, not this procedure's symbol.
		value = cg_value(tb_inst_uint(p->func, TB_TYPE_PTR, 0), proc_entity->type);
	} else if (value.node == nullptr) {
		value = cg_build_expr(p, proc_expr);
	}
	if (value.kind == cgValue_Addr) {
		value = cg_emit_load(p, value);
	}
	GB_ASSERT(value.kind == cgValue_Value);
	GB_ASSERT(value.node != nullptr);
	GB_ASSERT(is_type_proc(value.type));

	TEMPORARY_ALLOCATOR_GUARD();

	Type *proc_type_ = base_type(value.type);
	GB_ASSERT(proc_type_->kind == Type_Proc);
	TypeProc *pt = &proc_type_->Proc;

	GB_ASSERT(ce->split_args != nullptr);

	isize internal_param_count = 0;
	if (pt->params) for (Entity *e : pt->params->Tuple.variables) {
		if (e->kind == Entity_Variable) {
			internal_param_count += 1;
		}
	}
	GB_ASSERT(internal_param_count <= pt->param_count);

	auto args = array_make<cgValue>(temporary_allocator(), 0, internal_param_count);

	bool vari_expand = (ce->ellipsis.pos.line != 0);
	bool is_c_vararg = pt->c_vararg;

	for_array(i, ce->split_args->positional) {
		Entity *e = pt->params->Tuple.variables[i];
		if (e->kind == Entity_TypeName) {
			continue;
		} else if (e->kind == Entity_Constant) {
			continue;
		}

		GB_ASSERT(e->kind == Entity_Variable);
		if (pt->variadic && pt->variadic_index == i) {
			cgValue variadic_args = cg_const_nil(p, e->type);
			auto variadic = slice(ce->split_args->positional, pt->variadic_index, ce->split_args->positional.count);
			if (variadic.count != 0) {
				// variadic call argument generation
				Type *slice_type = e->type;
				GB_ASSERT(slice_type->kind == Type_Slice);

				if (is_c_vararg) {
					GB_ASSERT(!vari_expand);

					Type *elem_type = slice_type->Slice.elem;

					for (Ast *var_arg : variadic) {
						cgValue arg = cg_build_expr(p, var_arg);
						if (is_type_any(elem_type)) {
							// NOTE(odin-tilde): mirror lb — untyped nil varargs
							// become nil rawptr, not a conv to untyped nil.
							if (is_type_untyped_nil(arg.type)) {
								arg = cg_const_nil(p, t_rawptr);
							}
							array_add(&args, cg_emit_conv(p, arg, default_type(arg.type)));
						} else {
							array_add(&args, cg_emit_conv(p, arg, elem_type));
						}
					}
					break;
				} else if (vari_expand) {
					GB_ASSERT(variadic.count == 1);
					variadic_args = cg_build_expr(p, variadic[0]);
					variadic_args = cg_emit_conv(p, variadic_args, slice_type);
				} else {
					Type *elem_type = slice_type->Slice.elem;

					auto var_args = array_make<cgValue>(temporary_allocator(), 0, variadic.count);
					for (Ast *var_arg : variadic) {
						cgValue v = cg_build_expr(p, var_arg);
						cg_append_tuple_values(p, &var_args, v);
					}
					isize slice_len = var_args.count;
					if (slice_len > 0) {
						cgAddr slice = cg_add_local(p, slice_type, nullptr, true);
						cgAddr base_array = cg_add_local(p, alloc_type_array(elem_type, slice_len), nullptr, true);

						for (isize i = 0; i < var_args.count; i++) {
							cgValue addr = cg_emit_array_epi(p, base_array.addr, cast(i32)i);
							cgValue var_arg = var_args[i];
							var_arg = cg_emit_conv(p, var_arg, elem_type);
							cg_emit_store(p, addr, var_arg);
						}

						cgValue base_elem = cg_emit_array_epi(p, base_array.addr, 0);
						cgValue len = cg_const_int(p, t_int, slice_len);
						cg_fill_slice(p, slice, base_elem, len);

						variadic_args = cg_addr_load(p, slice);
					}
				}
			}
			array_add(&args, variadic_args);

			break;
		} else {
			cgValue value = cg_build_expr(p, ce->split_args->positional[i]);
			cg_append_tuple_values(p, &args, value);
		}
	}

	if (!is_c_vararg) {
		array_resize(&args, internal_param_count);
	}

	for (Ast *arg : ce->split_args->named) {
		ast_node(fv, FieldValue, arg);
		GB_ASSERT(fv->field->kind == Ast_Ident);
		String name = fv->field->Ident.token.string;
		gb_unused(name);
		isize param_index = lookup_procedure_parameter(pt, name);
		GB_ASSERT(param_index >= 0);

		cgValue value = cg_build_expr(p, fv->value);
		GB_ASSERT(!is_type_tuple(value.type));
		// NOTE(odin-tilde): `lookup_procedure_parameter` returns the index in
		// the FULL parameter tuple (including TypeName/Constant entries), but
		// `args` only holds slots for Entity_Variable parameters — the
		// positional loop skips non-Variable entries. Map the tuple index to
		// the variable ordinal. Hit by `make(Object, allocator=..., loc=...)`
		// whose callee is proc($T, Allocator, Source_Code_Location).
		isize var_index = 0;
		for (isize i = 0; i < param_index; i++) {
			Entity *pe = pt->params->Tuple.variables[i];
			if (pe->kind == Entity_Variable) {
				var_index += 1;
			}
		}
		GB_ASSERT(pt->params->Tuple.variables[param_index]->kind == Entity_Variable);
		args[var_index] = value;
	}

	TokenPos pos = ast_token(ce->proc).pos;


	if (pt->params != nullptr)  {
		isize min_count = internal_param_count;
		if (is_c_vararg) {
			min_count -= 1;
		}
		GB_ASSERT_MSG(args.count >= min_count, "in %.*s", LIT(p->name));
		isize arg_index = 0;
		for_array(param_index, pt->params->Tuple.variables) {
			Entity *e = pt->params->Tuple.variables[param_index];
			if (e->kind == Entity_TypeName) {
				continue;
			} else if (e->kind == Entity_Constant) {
				continue;
			}
			GB_ASSERT(e->kind == Entity_Variable);

			if (pt->variadic && param_index == pt->variadic_index) {
				// NOTE(odin-tilde): mirror lb — the variadic parameter is never
				// conv'd to its slice type. For !c_vararg it already holds the
				// packed slice (or nil when missing); for c_vararg the varargs
				// were appended individually and pass through untouched.
				if (!is_c_vararg && args[arg_index].node == nullptr) {
					args[arg_index++] = cg_const_nil(p, e->type);
					continue;
				}
				arg_index++;
				continue;
			}

			cgValue arg = args[arg_index];
			if (arg.node == nullptr) {
				GB_ASSERT(e->kind == Entity_Variable);
				args[arg_index++] = cg_handle_param_value(p, e->type, e->Variable.param_value, pos);
			} else {
				args[arg_index++] = cg_emit_conv(p, arg, e->type);
			}
		}
	}

	isize final_count = is_c_vararg ? args.count : internal_param_count;
	auto call_args = slice(args, 0, final_count);

	cgValue result = is_objc_call ? cg_objc_auto_send(p, expr, call_args) : cg_emit_call(p, value, call_args);

	// NOTE(odin-tilde): @(deferred_in/out=...) procedure attributes — mirrors
	// lb_build_call_expr: after the call, register the associated deferred
	// procedure on the caller's current scope so it runs at scope exit
	// (e.g. sync.mutex_guard registering mutex_unlock).
	if (proc_entity != nullptr && proc_entity->kind == Entity_Procedure &&
	    entity_has_deferred_procedure(proc_entity)) {
		DeferredProcedureKind kind = proc_entity->Procedure.deferred_procedure.kind;
		Entity *deferred_entity = proc_entity->Procedure.deferred_procedure.entity;
		cgValue deferred = cg_find_procedure_value_from_entity(p->module, deferred_entity);

		bool by_ptr = false;
		Array<cgValue> result_as_args = {};
		switch (kind) {
		case DeferredProcedure_none:
			break;
		case DeferredProcedure_in_by_ptr:
			by_ptr = true;
			/*fallthrough*/
		case DeferredProcedure_in:
			result_as_args = array_make<cgValue>(heap_allocator(), call_args.count);
			for_array(i, call_args) {
				result_as_args[i] = call_args[i];
			}
			break;
		case DeferredProcedure_out_by_ptr:
			by_ptr = true;
			/*fallthrough*/
		case DeferredProcedure_out:
			result_as_args = array_make<cgValue>(heap_allocator(), 0, 2);
			cg_append_tuple_values(p, &result_as_args, result);
			break;
		case DeferredProcedure_in_out_by_ptr:
			by_ptr = true;
			/*fallthrough*/
		case DeferredProcedure_in_out:
			{
				result_as_args = array_make<cgValue>(heap_allocator(), 0, call_args.count+2);
				for_array(i, call_args) {
					array_add(&result_as_args, call_args[i]);
				}
				cg_append_tuple_values(p, &result_as_args, result);
			}
			break;
		}
		if (by_ptr) {
			for_array(i, result_as_args) {
				cgValue arg_ptr = cg_address_from_load_or_generate_local(p, result_as_args[i]);
				result_as_args[i] = arg_ptr;
			}
		}

		if (kind != DeferredProcedure_none) {
			cg_add_defer_proc(p, p->scope_index, deferred, slice(result_as_args, 0, result_as_args.count));
		}
	}

	return result;
}



gb_internal cgValue cg_hasher_proc_value_for_type(cgProcedure *p, Type *type) {
	cgProcedure *found = cg_hasher_proc_for_type(p->module, type);
	return cg_value(tb_inst_get_symbol_address(p->func, found->symbol), found->type);
}

gb_internal cgValue cg_equal_proc_value_for_type(cgProcedure *p, Type *type) {
	cgProcedure *found = cg_equal_proc_for_type(p->module, type);
	return cg_value(tb_inst_get_symbol_address(p->func, found->symbol), found->type);
}



gb_internal cgProcedure *cg_equal_proc_for_type(cgModule *m, Type *type) {
	type = base_type(type);
	GB_ASSERT(is_type_comparable(type));

	mutex_lock(&m->generated_procs_mutex);
	defer (mutex_unlock(&m->generated_procs_mutex));

	cgProcedure **found = map_get(&m->equal_procs, type);
	if (found) {
		return *found;
	}

	String proc_name = cg_typed_generated_name("__$equal", type);

	// NOTE(odin-tilde): dedup structurally identical twins by name (see
	// cgModule.generated_procs_by_name).
	if (cgProcedure **by_name = string_map_get(&m->generated_procs_by_name, string_hash_string(proc_name))) {
		map_set(&m->equal_procs, type, *by_name);
		return *by_name;
	}

	cgProcedure *p = cg_procedure_create_dummy(m, proc_name, t_equal_proc, TB_LINKAGE_PRIVATE);
	string_map_set(&m->generated_procs_by_name, proc_name, p);
	map_set(&m->equal_procs, type, p);
	p->split_returns_index = 2;

	cg_procedure_begin(p);

	TB_Node *x = tb_inst_param(p->func, 0);
	TB_Node *y = tb_inst_param(p->func, 1);
	GB_ASSERT(x->dt.type == TB_TAG_PTR);
	GB_ASSERT(y->dt.type == TB_TAG_PTR);

	TB_DataType ret_dt = TB_PROTOTYPE_RETURNS(p->proto)->dt;

	TB_Node *node_true  = tb_inst_uint(p->func, ret_dt, true);
	TB_Node *node_false = tb_inst_uint(p->func, ret_dt, false);

	TB_Node *same_ptr_region = cg_control_region(p, "same_ptr");
	TB_Node *diff_ptr_region = cg_control_region(p, "diff_ptr");

	TB_Node *is_same_ptr = tb_inst_cmp_eq(p->func, x, y);
	tb_inst_if(p->func, is_same_ptr, same_ptr_region, diff_ptr_region);

	tb_inst_set_control(p->func, same_ptr_region);
	tb_inst_ret(p->func, 1, &node_true);

	tb_inst_set_control(p->func, diff_ptr_region);

	Type *pt = alloc_type_pointer(type);
	cgValue lhs = cg_value(x, pt);
	cgValue rhs = cg_value(y, pt);

	if (type->kind == Type_Struct) {
		type_set_offsets(type);

		TB_Node *false_region  = cg_control_region(p, "bfalse");
		cgValue res = cg_const_bool(p, t_bool, true);

		for_array(i, type->Struct.fields) {
			TB_Node *next_region = cg_control_region(p, "btrue");

			cgValue plhs  = cg_emit_struct_ep(p, lhs, i);
			cgValue prhs  = cg_emit_struct_ep(p, rhs, i);
			cgValue left  = cg_emit_load(p, plhs);
			cgValue right = cg_emit_load(p, prhs);
			cgValue ok    = cg_emit_comp(p, Token_CmpEq, left, right);

			cg_emit_if(p, ok, next_region, false_region);

			cg_emit_goto(p, next_region);
			tb_inst_set_control(p->func, next_region);
		}

		tb_inst_ret(p->func, 1, &node_true);
		tb_inst_set_control(p->func, false_region);
		tb_inst_ret(p->func, 1, &node_false);

	} else if (type->kind == Type_Union) {
		if (type_size_of(type) == 0) {
			tb_inst_ret(p->func, 1, &node_true);
		} else if (is_type_union_maybe_pointer(type)) {
			Type *v = type->Union.variants[0];
			Type *pv = alloc_type_pointer(v);

			cgValue left  = cg_emit_load(p, cg_emit_conv(p, lhs, pv));
			cgValue right = cg_emit_load(p, cg_emit_conv(p, rhs, pv));
			cgValue ok = cg_emit_comp(p, Token_CmpEq, left, right);
			cg_build_return_stmt_internal_single(p, ok);
		} else {
			TB_Node *false_region  = cg_control_region(p, "bfalse");
			TB_Node *switch_region = cg_control_region(p, "bswitch");

			cgValue lhs_tag = cg_emit_load(p, cg_emit_union_tag_ptr(p, lhs));
			cgValue rhs_tag = cg_emit_load(p, cg_emit_union_tag_ptr(p, rhs));

			cgValue tag_eq = cg_emit_comp(p, Token_CmpEq, lhs_tag, rhs_tag);
			cg_emit_if(p, tag_eq, switch_region, false_region);

			size_t entry_count = type->Union.variants.count;
			if (type->Union.kind != UnionType_no_nil) {
				entry_count += 1;
			}

			size_t entry_offset = 0;

			TB_SwitchEntry *keys = gb_alloc_array(temporary_allocator(), TB_SwitchEntry, entry_count);
			if (type->Union.kind != UnionType_no_nil) {
				TB_Node *region = cg_control_region(p, "bcase");
				keys[entry_offset].key   = 0;
				keys[entry_offset].value = region;
				entry_offset += 1;
			}
			for (isize i = 0; i < type->Union.variants.count; i++) {
				TB_Node *region = cg_control_region(p, "bcase");
				Type *variant = type->Union.variants[i];
				keys[entry_offset+i].key = union_variant_index_checked(type, variant);
				keys[entry_offset+i].value = region;
			}

			// NOTE(odin-tilde): the switch must be emitted BEFORE the case
			// bodies — tb_builder_label_set nulls the builder's current
			// block when the target region has no predecessors, so entering
			// a case region before the branch registers its edge leaves the
			// builder with no control block and the next emission segfaults.
			tb_inst_set_control(p->func, switch_region);
			TB_DataType tag_dt = cg_data_type(lhs_tag.type);
			GB_ASSERT(lhs_tag.kind == cgValue_Value);
			tb_inst_branch(p->func, tag_dt, lhs_tag.node, false_region, entry_count, keys);

			if (type->Union.kind != UnionType_no_nil) {
				tb_inst_set_control(p->func, keys[0].value);
				cgValue ok = cg_const_bool(p, t_bool, true);
				cg_build_return_stmt_internal_single(p, ok);
			}
			for (isize i = 0; i < type->Union.variants.count; i++) {
				tb_inst_set_control(p->func, keys[entry_offset+i].value);
				Type *variant = type->Union.variants[i];
				Type *vp = alloc_type_pointer(variant);
				cgValue left  = cg_emit_load(p, cg_emit_conv(p, lhs, vp));
				cgValue right = cg_emit_load(p, cg_emit_conv(p, rhs, vp));
				cgValue ok = cg_emit_comp(p, Token_CmpEq, left, right);
				cg_build_return_stmt_internal_single(p, ok);
			}

			tb_inst_set_control(p->func, false_region);
			tb_inst_ret(p->func, 1, &node_false);
		}
	} else {
		cgValue left  = cg_lvalue_addr(x, type);
		cgValue right = cg_lvalue_addr(y, type);
		cgValue ok = cg_emit_comp(p, Token_CmpEq, left, right);
		cg_build_return_stmt_internal_single(p, ok);
	}

	cg_procedure_end(p);

	return p;
}


gb_internal cgValue cg_simple_compare_hash(cgProcedure *p, Type *type, cgValue data, cgValue seed) {
	TEMPORARY_ALLOCATOR_GUARD();

	GB_ASSERT_MSG(is_type_simple_compare(type), "%s", type_to_string(type));

	auto args = slice_make<cgValue>(temporary_allocator(), 3);
	args[0] = data;
	args[1] = seed;
	args[2] = cg_const_int(p, t_int, type_size_of(type));
	return cg_emit_runtime_call(p, "default_hasher", args);
}





gb_internal cgProcedure *cg_hasher_proc_for_type(cgModule *m, Type *type) {
	type = base_type(type);
	GB_ASSERT(is_type_valid_for_keys(type));

	mutex_lock(&m->generated_procs_mutex);
	defer (mutex_unlock(&m->generated_procs_mutex));

	cgProcedure **found = map_get(&m->hasher_procs, type);
	if (found) {
		return *found;
	}

	String proc_name = cg_typed_generated_name("__$hasher", type);

	// NOTE(odin-tilde): dedup structurally identical twins by name (see
	// cgModule.generated_procs_by_name).
	if (cgProcedure **by_name = string_map_get(&m->generated_procs_by_name, string_hash_string(proc_name))) {
		map_set(&m->hasher_procs, type, *by_name);
		return *by_name;
	}

	cgProcedure *p = cg_procedure_create_dummy(m, proc_name, t_hasher_proc, TB_LINKAGE_PRIVATE);
	string_map_set(&m->generated_procs_by_name, proc_name, p);
	map_set(&m->hasher_procs, type, p);
	p->split_returns_index = 2;

	cg_procedure_begin(p);
	defer (cg_procedure_end(p));

	TB_Node *x = tb_inst_param(p->func, 0); // data
	TB_Node *y = tb_inst_param(p->func, 1); // seed

	cgValue data = cg_value(x, t_rawptr);
	cgValue seed = cg_value(y, t_uintptr);

	if (is_type_simple_compare(type)) {
		cgValue res = cg_simple_compare_hash(p, type, data, seed);
		cg_build_return_stmt_internal_single(p, res);
		return p;
	}

	TEMPORARY_ALLOCATOR_GUARD();

	auto args = slice_make<cgValue>(temporary_allocator(), 2);

	if (type->kind == Type_Struct) {
		type_set_offsets(type);
		for_array(i, type->Struct.fields) {
			i64 offset = type->Struct.offsets[i];
			Entity *field = type->Struct.fields[i];
			cgValue field_hasher = cg_hasher_proc_value_for_type(p, field->type);

			TB_Node *ptr = tb_inst_member_access(p->func, data.node, offset);

			args[0] = cg_value(ptr, alloc_type_pointer(field->type));
			args[1] = seed;
			seed = cg_emit_call(p, field_hasher, args);
		}

		cg_build_return_stmt_internal_single(p, seed);
	} else if (type->kind == Type_Union) {
		if (type_size_of(type) == 0) {
			cg_build_return_stmt_internal_single(p, seed);
		} else if (is_type_union_maybe_pointer(type)) {
			Type *v = type->Union.variants[0];
			cgValue variant_hasher = cg_hasher_proc_value_for_type(p, v);

			args[0] = data;
			args[1] = seed;
			cgValue res = cg_emit_call(p, variant_hasher, args);
			cg_build_return_stmt_internal_single(p, res);
		} else {
			TB_Node *end_region = cg_control_region(p, "bend");
			TB_Node *switch_region = cg_control_region(p, "bswitch");

			cg_emit_goto(p, switch_region);

			size_t entry_count = type->Union.variants.count;
			TB_SwitchEntry *keys = gb_alloc_array(temporary_allocator(), TB_SwitchEntry, entry_count);
			for (size_t i = 0; i < entry_count; i++) {
				TB_Node *region = cg_control_region(p, "bcase");
				Type *variant = type->Union.variants[i];
				keys[i].key = union_variant_index_checked(type, variant);
				keys[i].value = region;

				tb_inst_set_control(p->func, region);

				cgValue variant_hasher = cg_hasher_proc_value_for_type(p, variant);

				args[0] = data;
				args[1] = seed;
				cgValue res = cg_emit_call(p, variant_hasher, args);
				cg_build_return_stmt_internal_single(p, res);
			}

			tb_inst_set_control(p->func, switch_region);

			cgValue tag_ptr = cg_emit_union_tag_ptr(p, data);
			cgValue tag = cg_emit_load(p, tag_ptr);

			TB_DataType tag_dt = cg_data_type(tag.type);
			GB_ASSERT(tag.kind == cgValue_Value);
			tb_inst_branch(p->func, tag_dt, tag.node, end_region, entry_count, keys);

			tb_inst_set_control(p->func, end_region);
			cg_build_return_stmt_internal_single(p, seed);
		}
	} else if (type->kind == Type_Array) {
		cgAddr pres = cg_add_local(p, t_uintptr, nullptr, false);
		cg_addr_store(p, pres, seed);

		cgValue elem_hasher = cg_hasher_proc_value_for_type(p, type->Array.elem);

		auto loop_data = cg_loop_start(p, type->Array.count, t_int);

		i64 stride = type_size_of(type->Array.elem);
		TB_Node *ptr = tb_inst_array_access(p->func, data.node, loop_data.index.node, stride);
		args[0] = cg_value(ptr, alloc_type_pointer(type->Array.elem));
		args[1] = cg_addr_load(p, pres);

		cgValue new_seed = cg_emit_call(p, elem_hasher, args);
		cg_addr_store(p, pres, new_seed);

		cg_loop_end(p, loop_data);

		cgValue res = cg_addr_load(p, pres);
		cg_build_return_stmt_internal_single(p, res);
	} else if (type->kind == Type_EnumeratedArray) {
		cgAddr pres = cg_add_local(p, t_uintptr, nullptr, false);
		cg_addr_store(p, pres, seed);

		cgValue elem_hasher = cg_hasher_proc_value_for_type(p, type->EnumeratedArray.elem);

		auto loop_data = cg_loop_start(p, type->EnumeratedArray.count, t_int);

		i64 stride = type_size_of(type->EnumeratedArray.elem);
		TB_Node *ptr = tb_inst_array_access(p->func, data.node, loop_data.index.node, stride);
		args[0] = cg_value(ptr, alloc_type_pointer(type->EnumeratedArray.elem));
		args[1] = cg_addr_load(p, pres);

		cgValue new_seed = cg_emit_call(p, elem_hasher, args);
		cg_addr_store(p, pres, new_seed);

		cg_loop_end(p, loop_data);

		cgValue res = cg_addr_load(p, pres);
		cg_build_return_stmt_internal_single(p, res);
	} else if (is_type_cstring(type)) {
		args[0] = data;
		args[1] = seed;
		cgValue res = cg_emit_runtime_call(p, "default_hasher_cstring", args);
		cg_build_return_stmt_internal_single(p, res);
	} else if (is_type_string(type)) {
		args[0] = data;
		args[1] = seed;
		cgValue res = cg_emit_runtime_call(p, "default_hasher_string", args);
		cg_build_return_stmt_internal_single(p, res);
	} else {
		GB_PANIC("Unhandled type for hasher: %s", type_to_string(type));
	}
	return p;
}