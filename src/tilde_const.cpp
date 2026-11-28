// Host-side byte swap of the low `size` bytes of v (for foreign-endian
// immediate constants; see the emission site below).
gb_internal u64 cg_host_bswap(u64 v, i64 size) {
	u64 r = 0;
	for (i64 i = 0; i < size; i++) {
		r = (r << 8) | ((v >> (8*i)) & 0xff);
	}
	return r;
}

gb_internal bool cg_is_expr_constant_zero(Ast *expr) {
	GB_ASSERT(expr != nullptr);
	auto v = exact_value_to_integer(expr->tav.value);
	if (v.kind == ExactValue_Integer) {
		return big_int_cmp_zero(&v.value_integer) == 0;
	}
	return false;
}

gb_internal cgValue cg_const_nil(cgModule *m, cgProcedure *p, Type *type) {
	GB_ASSERT(m != nullptr);
	Type *original_type = type;
	type = core_type(type);
	i64 size = type_size_of(type);
	i64 align = type_align_of(type);
	TB_DataType dt = cg_data_type(type);
	if (TB_IS_VOID_TYPE(dt)) {
		String name = cg_generated_name(m, p, "cnil");
		TB_Global *global = tb_global_create(m->mod, name.len, cast(char const *)name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
		tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), global, size, align, 0);

		TB_Symbol *symbol = cast(TB_Symbol *)global;
		if (p) {
			TB_Node *node = tb_inst_get_symbol_address(p->func, symbol);
			return cg_lvalue_addr(node, type);
		} else {
			return cg_value(symbol, type);
		}
	}

	if (is_type_internally_pointer_like(type)) {
		return cg_value(tb_inst_uint(p->func, dt, 0), type);
	} else if (is_type_integer(type) || is_type_boolean(type) || is_type_bit_set(type) || is_type_typeid(type)) {
		return cg_value(tb_inst_uint(p->func, dt, 0), type);
	} else if (is_type_float(type)) {
		switch (size) {
		case 2:
			return cg_value(tb_inst_uint(p->func, dt, 0), type);
		case 4:
			return cg_value(tb_inst_float32(p->func, 0), type);
		case 8:
			return cg_value(tb_inst_float64(p->func, 0), type);
		}
	}
	GB_PANIC("TODO(bill): cg_const_nil %s", type_to_string(original_type));
	return {};
}

gb_internal cgValue cg_const_nil(cgProcedure *p, Type *type) {
	return cg_const_nil(p->module, p, type);
}

gb_internal TB_Global *cg_global_const_string(cgModule *m, String const &str, Type *type, TB_Global *global, i64 offset);
gb_internal void cg_write_int_at_ptr(void *dst, i64 i, Type *original_type);

gb_internal void cg_global_source_code_location_const(cgModule *m, String const &proc_name, TokenPos pos, TB_Global *global, i64 offset) {
	// Source_Code_Location :: struct {
	// 	file_path:    string,
	// 	line, column: i32,
	// 	procedure:    string,
	// }

	i64 file_path_offset = type_offset_of(t_source_code_location, 0);
	i64 line_offset      = type_offset_of(t_source_code_location, 1);
	i64 column_offset    = type_offset_of(t_source_code_location, 2);
	i64 procedure_offset = type_offset_of(t_source_code_location, 3);

	String file_path = get_file_path_string(pos.file_id);
	if (file_path.len != 0) {
		cg_global_const_string(m, file_path, t_string, global, offset+file_path_offset);
	}

	void *line_ptr   = tb_global_add_region(m->mod, global, offset+line_offset,   4);
	void *column_ptr = tb_global_add_region(m->mod, global, offset+column_offset, 4);
	cg_write_int_at_ptr(line_ptr,   pos.line,   t_i32);
	cg_write_int_at_ptr(column_ptr, pos.column, t_i32);

	if (proc_name.len != 0) {
		cg_global_const_string(m, proc_name, t_string, global, offset+procedure_offset);
	}
}


gb_internal cgValue cg_emit_source_code_location_as_global(cgProcedure *p, String const &proc_name, TokenPos pos) {
	cgModule *m = p->module;
	String name = cg_generated_name(m, p, "scl");

	TB_Global *global = tb_global_create(m->mod, name.len, cast(char const *)name.text, cg_debug_type(m, t_source_code_location), TB_LINKAGE_PRIVATE);
	tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), global, type_size_of(t_source_code_location), type_align_of(t_source_code_location), 6);

	cg_global_source_code_location_const(m, proc_name, pos, global, 0);

	TB_Node *ptr = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)global);
	return cg_lvalue_addr(ptr, t_source_code_location);
}

gb_internal cgValue cg_emit_source_code_location_as_global(cgProcedure *p, Ast *node) {
	String proc_name = p->name;
	TokenPos pos = ast_token(node).pos;
	return cg_emit_source_code_location_as_global(p, proc_name, pos);
}

gb_internal void cg_write_big_int_at_ptr(void *dst, BigInt const *a, Type *original_type) {
	GB_ASSERT(build_context.endian_kind == TargetEndian_Little);
	size_t sz = cast(size_t)type_size_of(original_type);
	if (big_int_is_zero(a)) {
		gb_memset(dst, 0, sz);
		return;
	}
	u64 rop64[4] = {}; // 2 u64 is the maximum we will ever need, so doubling it will be fine :P
	u8 *rop = cast(u8 *)rop64;

	size_t max_count = 0;
	size_t written = 0;
	size_t size = 1;
	size_t nails = 0;
	mp_endian endian = MP_LITTLE_ENDIAN;

	max_count = mp_pack_count(a, nails, size);
	if (sz < max_count) {
		debug_print_big_int(a);
		gb_printf_err("%s -> %tu\n", type_to_string(original_type), sz);;
	}
	GB_ASSERT_MSG(sz >= max_count, "max_count: %tu, sz: %tu, written: %tu, type %s", max_count, sz, written, type_to_string(original_type));
	GB_ASSERT(gb_size_of(rop64) >= sz);

	mp_err err = mp_pack(rop, sz, &written,
	                     MP_LSB_FIRST,
	                     size, endian, nails,
	                     a);
	GB_ASSERT(err == MP_OKAY);

	// NOTE(odin-tilde): mp_pack only packs the magnitude and drops the
	// sign, so materialize negative values as two's complement within the
	// destination width (rop is little-endian: rop[0] is the LSB).
	if (a->sign == MP_NEG) {
		for (size_t i = 0; i < sz; i++) {
			rop[i] = ~rop[i];
		}
		for (size_t i = 0; i < sz; i++) {
			rop[i] += 1;
			if (rop[i] != 0) {
				break;
			}
		}
	}

	if (!is_type_endian_little(original_type)) {
		for (size_t i = 0; i < sz/2; i++) {
			u8 tmp = rop[i];
			rop[i] = rop[sz-1-i];
			rop[sz-1-i] = tmp;
		}
	}

	gb_memcopy(dst, rop, sz);
	return;
}


gb_internal void cg_write_int_at_ptr(void *dst, i64 i, Type *original_type) {
	ExactValue v = exact_value_i64(i);
	cg_write_big_int_at_ptr(dst, &v.value_integer, original_type);
}
gb_internal void cg_write_uint_at_ptr(void *dst, u64 i, Type *original_type) {
	ExactValue v = exact_value_u64(i);
	cg_write_big_int_at_ptr(dst, &v.value_integer, original_type);
}

// PATCH(odin-tilde): `#load(file, []T)` reaches the backend as a String
// value (the file's bytes) typed as a slice of T. The slice points at the
// embedded bytes and its length is bytes / size_of(T), truncated — measured
// from LLVM: a 25-byte file loaded as []struct{size 10} has len 2, as []i16
// it has len 12. Only string / u8 slices used to be accepted here; any other
// element type panicked the compiler (core/rexcode/isa/*/tests, 12 ISAs).
gb_internal i64 cg_const_string_elem_len(String const &str, Type *type) {
	Type *bt = base_type(type);
	if (bt != nullptr && bt->kind == Type_Slice) {
		i64 elem_size = type_size_of(core_type(bt->Slice.elem));
		if (elem_size > 0) {
			return str.len / elem_size;
		}
	}
	return str.len;
}

// Alignment for the embedded bytes of a string/`#load` constant: a slice of
// wider elements must point at properly aligned storage.
gb_internal i64 cg_const_string_data_align(Type *type) {
	Type *bt = base_type(type);
	if (bt != nullptr && bt->kind == Type_Slice) {
		return gb_max(type_align_of(bt->Slice.elem), 1);
	}
	return 1;
}

// NOTE(odin-tilde): string constants are interned by content. Codegen
// creates them from every worker thread, so the counter that used to number
// them handed the numbers out in worker-interleaving order; the export
// layout orders same-ordinal globals by name, so the same string sat at a
// different address on every build. The name is a hash of the content now,
// which also merges identical strings (LLVM pools them too).
gb_internal TB_Global *cg_string_const_data(cgModule *m, String const &str, bool utf16, i64 align) {
	StringMap<TB_Global *> *map = utf16 ? &m->string_data16 : &m->string_data;
	char buf[64] = {};
	isize n = gb_snprintf(buf, gb_size_of(buf)-1, "%s$m$%016llx", utf16 ? "csb16" : "csb",
	                      cast(unsigned long long)gb_murmur64(str.text, str.len));
	String name = make_string(cast(u8 *)buf, n-1);
	StringHashKey key = string_hash_string(name);

	TB_Global *g = nullptr;
	mutex_lock(&m->string_const_mutex);
	TB_Global **found = string_map_get(map, key);
	if (found != nullptr) {
		g = *found;
	} else {
		String perm_name = make_string(cast(u8 *)gb_alloc_str_len(permanent_allocator(), buf, n-1), n-1);
		g = tb_global_create(m->mod, perm_name.len, cast(char const *)perm_name.text, nullptr, TB_LINKAGE_PRIVATE);
		i64 size;
		if (utf16) {
			TEMPORARY_ALLOCATOR_GUARD();
			String16 s16 = string_to_string16(temporary_allocator(), str);
			size = (s16.len+1)*2;
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), g, size, 2, 1);
			u8 *data = cast(u8 *)tb_global_add_region(m->mod, g, 0, size);
			gb_memcopy(data, s16.text, s16.len*2);
			data[s16.len*2+0] = 0;
			data[s16.len*2+1] = 0;
		} else {
			size = str.len+1;
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), g, size, align, 1);
			u8 *data = cast(u8 *)tb_global_add_region(m->mod, g, 0, size);
			gb_memcopy(data, str.text, str.len);
			data[str.len] = 0;
		}
		string_map_set(map, perm_name, g);
	}
	mutex_unlock(&m->string_const_mutex);
	return g;
}

// the {ptr, len} global of a string constant; the element length of a []T
// conversion depends on T, so the type is part of the key
gb_internal TB_Global *cg_string_const_head(cgModule *m, String const &str, Type *type, bool utf16) {
	StringMap<TB_Global *> *map = utf16 ? &m->string_head16 : &m->string_head;
	TEMPORARY_ALLOCATOR_GUARD();
	gbString ts = type_to_string(type);
	u64 type_hash = gb_murmur64(ts, gb_string_length(ts));
	gb_string_free(ts);

	char buf[96] = {};
	isize n = gb_snprintf(buf, gb_size_of(buf)-1, "%s$m$%016llx$%016llx", utf16 ? "cstr16" : "cstr",
	                      cast(unsigned long long)gb_murmur64(str.text, str.len), cast(unsigned long long)type_hash);
	String name = make_string(cast(u8 *)buf, n-1);
	StringHashKey key = string_hash_string(name);

	TB_Global *g = nullptr;
	mutex_lock(&m->string_const_mutex);
	TB_Global **found = string_map_get(map, key);
	if (found != nullptr) {
		g = *found;
	} else {
		String perm_name = make_string(cast(u8 *)gb_alloc_str_len(permanent_allocator(), buf, n-1), n-1);
		g = tb_global_create(m->mod, perm_name.len, cast(char const *)perm_name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
		tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), g, type_size_of(type), type_align_of(type), 2);
		string_map_set(map, perm_name, g);
	}
	mutex_unlock(&m->string_const_mutex);
	return g;
}

gb_internal TB_Global *cg_global_const_string(cgModule *m, String const &str, Type *type, TB_Global *global, i64 offset) {
	// NOTE(odin-tilde): a string constant may also be typed []u8 (constant
	// `[]u8("...")` conversion, seen in compress) — a slice is layout
	// identical to a string {ptr, len}, so it shares the 8-bit path below.
	// Any other slice type is a `#load` (see cg_const_string_elem_len).
	Type *bt_str = base_type(type);
	bool is_slice = bt_str->kind == Type_Slice;
	if (!(is_type_string(type) || is_type_cstring(type) || is_type_string16(type) || is_type_cstring16(type) || is_slice)) {
		GB_PANIC("constant string written with destination type %s (base %s)", type_to_string(type), type_to_string(bt_str));
	}

	bool is_utf16 = is_type_string16(type) || is_type_cstring16(type);

	// LLVM uses a null data pointer for an empty string/string16/slice.
	// A rodata pointer makes delete("") a bad free.
	if (str.len == 0 && !is_type_cstring(type) && !is_type_cstring16(type)) {
		if (global == nullptr) {
			global = cg_string_const_head(m, str, type, is_utf16);
		}
		void *ptr_slot = tb_global_add_region(m->mod, global, offset+0, build_context.ptr_size);
		cg_write_uint_at_ptr(ptr_slot, 0, t_uintptr);
		void *len_ptr = tb_global_add_region(m->mod, global, offset+build_context.int_size, build_context.int_size);
		cg_write_int_at_ptr(len_ptr, 0, t_int);
		return global;
	}

	// NOTE(odin-tilde): UTF-16 strings are backed by UTF-16 bytes, then a
	// reloc (cstring16) or reloc+len (string16), mirroring cg_const_value.
	TB_Global *str_global = cg_string_const_data(m, str, is_utf16, cg_const_string_data_align(type));

	if (is_type_cstring(type) || is_type_cstring16(type)) {
		if (global) {
			tb_global_add_symbol_reloc(m->mod, global, offset+0, cast(TB_Symbol *)str_global);
		}
		return str_global;
	}

	if (global == nullptr) {
		global = cg_string_const_head(m, str, type, is_utf16);
	}

	tb_global_add_symbol_reloc(m->mod, global, offset+0, cast(TB_Symbol *)str_global);
	i64 len;
	if (is_utf16) {
		TEMPORARY_ALLOCATOR_GUARD();
		len = string_to_string16(temporary_allocator(), str).len;
	} else {
		len = cg_const_string_elem_len(str, type);
	}
	void *len_ptr = tb_global_add_region(m->mod, global, offset+build_context.int_size, build_context.int_size);
	cg_write_int_at_ptr(len_ptr, len, t_int);

	return global;
}

gb_internal bool cg_elem_type_can_be_constant(Type *t) {
	t = base_type(t);
	if (t == t_invalid) {
		return false;
	}
	if (is_type_dynamic_array(t) || is_type_map(t)) {
		return false;
	}
	return true;
}


gb_internal bool cg_is_elem_const(Ast *elem, Type *elem_type) {
	if (!cg_elem_type_can_be_constant(elem_type)) {
		return false;
	}
	if (elem->kind == Ast_FieldValue) {
		elem = elem->FieldValue.value;
	}
	TypeAndValue tav = type_and_value_of_expr(elem);
	GB_ASSERT_MSG(tav.mode != Addressing_Invalid, "%s %s", expr_to_string(elem), type_to_string(tav.type));
	return tav.value.kind != ExactValue_Invalid;
}

gb_internal bool cg_is_nested_possibly_constant(Type *ft, Selection const &sel, Ast *elem) {
	GB_ASSERT(!sel.indirect);
	for (i32 index : sel.index) {
		Type *bt = base_type(ft);
		switch (bt->kind) {
		case Type_Struct:
			// if (bt->Struct.is_raw_union) {
				// return false;
			// }
			ft = bt->Struct.fields[index]->type;
			break;
		case Type_Array:
			ft = bt->Array.elem;
			break;
		default:
			return false;
		}
	}
	return cg_is_elem_const(elem, ft);
}

gb_internal i64 cg_global_const_calculate_region_count_from_basic_type(Type *type) {
	type = core_type(type);

	switch (type->kind) {
	case Type_Basic:
		switch (type->Basic.kind) {
		case Basic_string:  // ^u8 + int
		case Basic_any:     // rawptr + typeid
			return 2;
		}
		return 1;
	case Type_Pointer:
	case Type_MultiPointer:
		return 2; // allows for offsets
	case Type_Proc:
		return 1;
	case Type_Slice:
		return 3; // alows for offsets
	case Type_DynamicArray:
		return 5;
	case Type_Map:
		return 4;

	case Type_Enum:
	case Type_BitSet:
	case Type_BitField:
		return 1;


	case Type_Matrix:
		return 1;

	case Type_Array:
		{
			Type *elem = type->Array.elem;
			i64 count = cg_global_const_calculate_region_count_from_basic_type(elem);
			return count*type->Array.count;
		}
	case Type_EnumeratedArray:
		{
			Type *elem = type->EnumeratedArray.elem;
			i64 count = cg_global_const_calculate_region_count_from_basic_type(elem);
			return count*type->EnumeratedArray.count;
		}

	case Type_FixedCapacityDynamicArray:
		{
			// layout: { [capacity]elem data, padding, int len }
			Type *elem = type->FixedCapacityDynamicArray.elem;
			i64 count = cg_global_const_calculate_region_count_from_basic_type(elem);
			return count*type->FixedCapacityDynamicArray.capacity + 1; // +1 for len
		}

	case Type_Struct:
		if (type->Struct.is_raw_union) {
			i64 max_count = 0;
			for (Entity *f : type->Struct.fields) {
				i64 count = cg_global_const_calculate_region_count_from_basic_type(f->type);
				max_count = gb_max(count, max_count);
			}
			return max_count;
		} else {
			i64 max_count = 0;
			for (Entity *f : type->Struct.fields) {
				max_count += cg_global_const_calculate_region_count_from_basic_type(f->type);
			}
			return max_count;
		}
		break;
	case Type_Union:
		{
			i64 max_count = 0;
			for (Type *t : type->Union.variants) {
				i64 count = cg_global_const_calculate_region_count_from_basic_type(t);
				max_count = gb_max(count, max_count);
			}
			return max_count+1;
		}
		break;

	default:
		GB_PANIC("TODO(bill): %s", type_to_string(type));
		break;
	}
	return -1;
}
gb_internal isize cg_global_const_calculate_region_count(ExactValue const &value, Type *type) {
	Type *bt = base_type(type);
	if (is_type_array(type) && value.kind == ExactValue_String && !is_type_u8(core_array_type(type))) {
		if (is_type_rune_array(type)) {
			return 1;
		}

		Type *et = base_array_type(type);
		i64 base_count = 2;
		if (is_type_cstring(et)) {
			base_count = 1;
		}
		return base_count * bt->Array.count;
	} else if (is_type_u8_array(type) && value.kind == ExactValue_String) {
		return 1;
	} else if (is_type_array(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_String &&
		value.kind != ExactValue_Compound) {
		Type *elem = type->Array.elem;

		i64 base_count = cg_global_const_calculate_region_count(value, elem);
		return base_count * type->Array.count;
	} else if (is_type_matrix(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_Compound) {
		return 1;
	} else if (is_type_simd_vector(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_Compound) {
		return 1;
	}

	isize count = 0;
	switch (value.kind) {
	case ExactValue_Invalid:
		return 0;
	case ExactValue_Bool:
	case ExactValue_Float:
	case ExactValue_Typeid:
	case ExactValue_Complex:
	case ExactValue_Quaternion:
		return 1;
	case ExactValue_Integer:
		// An enum constant stored into a union is still an integer value.
		// The payload and the tag are two regions (see
		// cg_global_const_add_region_dst). A shared-nil zero writes neither,
		// so 2 is an upper bound.
		if (is_type_union(type)) {
			return 2;
		}
		return 1;
	case ExactValue_Pointer:
		return 2;

	case ExactValue_Procedure:
		return 1;

	case ExactValue_String:
		if (is_type_string(type)) {
			return 3;
		} else if (is_type_cstring(type) || is_type_array_like(type)) {
			return 2;
		}
		return 3;

	case ExactValue_Compound: {
		ast_node(cl, CompoundLit, value.value_compound);
		Type *bt = base_type(type);
		switch (bt->kind) {
		case Type_Basic:
		case Type_Enum:
		case Type_Pointer:
		case Type_MultiPointer:
		case Type_Proc:
			// PATCH(odin-tilde): the checker folds a selector on a bit_field
			// CONSTANT (`G1.a` where `G1 :: Flags{a = true}`) into a constant
			// typed as the FIELD but still holding the WHOLE compound literal.
			// A scalar type cannot hold a compound: nothing is written (the
			// storage stays zero), which is exactly what LLVM's constant path
			// yields for the same value. Used to be a compiler panic.
			return 0;

		case Type_Struct:
			// PATCH(odin-tilde): empty compound literals (`T{}`) have no
			// elems to inspect — guard before peeking at elems[0].
			if (cl->elems.count > 0 && cl->elems[0]->kind == Ast_FieldValue) {
				for (isize i = 0; i < cl->elems.count; i++) {
					ast_node(fv, FieldValue, cl->elems[i]);
					InternedString name = fv->field->Ident.interned;

					Selection sel = lookup_field(type, name, false);
					GB_ASSERT(!sel.indirect);

					Entity *f = bt->Struct.fields[sel.index[0]];

					if (!cg_elem_type_can_be_constant(f->type)) {
						continue;
					}

					if (sel.index.count == 1) {
						count += cg_global_const_calculate_region_count(fv->value->tav.value, f->type);
					} else {
						count += 1; // just in case
						if (cg_is_nested_possibly_constant(type, sel, fv->value)) {
							Type *cv_type = sel.entity->type;
							count += cg_global_const_calculate_region_count(fv->value->tav.value, cv_type);
						}
					}
				}
			} else {
				for_array(i, cl->elems) {
					i64 field_index = i;
					Ast *elem = cl->elems[i];
					TypeAndValue tav = elem->tav;
					Entity *f = bt->Struct.fields[field_index];
					if (!cg_elem_type_can_be_constant(f->type)) {
						continue;
					}

					ExactValue value = {};
					if (tav.mode != Addressing_Invalid) {
						value = tav.value;
					}
					// PATCH(odin-tilde): count against the field's type, not
					// the struct's — a nested compound elem recursing with the
					// outer struct type indexes its own elems against the outer
					// fields array and overruns it (compress hit this).
					count += cg_global_const_calculate_region_count(value, f->type);
				}
			}
			break;
		case Type_Array:
		case Type_EnumeratedArray:
		case Type_SimdVector: {
			Type *et = base_array_type(bt);
			if (!cg_elem_type_can_be_constant(et)) {
				break;
			}
			for (Ast *elem : cl->elems) {
				if (elem->kind == Ast_FieldValue) {
					ast_node(fv, FieldValue, elem);
					ExactValue const &value = elem->FieldValue.value->tav.value;
					if (is_ast_range(fv->field)) {
						ast_node(ie, BinaryExpr, fv->field);
						TypeAndValue lo_tav = ie->left->tav;
						TypeAndValue hi_tav = ie->right->tav;
						GB_ASSERT(lo_tav.mode == Addressing_Constant);
						GB_ASSERT(hi_tav.mode == Addressing_Constant);

						TokenKind op = ie->op.kind;
						i64 lo = exact_value_to_i64(lo_tav.value);
						i64 hi = exact_value_to_i64(hi_tav.value);
						if (op != Token_RangeHalf) {
							hi += 1;
						}

						for (i64 i = lo; i < hi; i++) {
							count += cg_global_const_calculate_region_count(value, et);
						}
					} else {
						count += cg_global_const_calculate_region_count(value, et);
					}
				} else {
					ExactValue const &value = elem->tav.value;
					count += cg_global_const_calculate_region_count(value, et);
				}
			}
		} break;

		case Type_BitSet:
			return 1;
		case Type_BitField:
			// one packed storage region (see cg_global_const_bit_field)
			return 1;
		case Type_Matrix:
			return 1;

		case Type_Slice:
			return 3;

		case Type_Union: {
			// NOTE(odin-tilde): payload regions (counted with the variant's
			// own type) + one tag region.
			Type *vt = type_of_expr(value.value_compound);
			if (!union_is_variant_of(bt, vt)) {
				// nil union constant — everything stays zero
				return 0;
			}
			return cg_global_const_calculate_region_count(value, vt)+1;
		}

		default:
			GB_PANIC("TODO(bill): %s", type_to_string(type));
			break;
		}
	}break;
	}
	return count;
}

gb_internal TB_Global *cg_global_const_comp_literal(cgModule *m, Type *type, ExactValue const &value, TB_Global *global, i64 base_offset);

// NOTE(odin-tilde): resolve a constant procedure value to its TB symbol,
// mirroring lb_global_const's ExactValue_Procedure handling (LLVM backend):
// anonymous proc literals are generated on demand, Entity_Constant chains
// are followed, and unspecialized polymorphic procedures resolve to nullptr
// (the caller stores nil in that case).
gb_internal TB_Symbol *cg_global_const_procedure_symbol(cgModule *m, ExactValue value) {
	GB_ASSERT(value.kind == ExactValue_Procedure);
	for (;;) {
		Ast *expr = unparen_expr(value.value_procedure);
		GB_ASSERT(expr != nullptr);
		if (expr->kind == Ast_ProcLit) {
			cgProcedure *anon = cg_procedure_generate_anonymous(m, expr, nullptr);
			GB_ASSERT(anon != nullptr && anon->symbol != nullptr);
			return anon->symbol;
		}
		Entity *e = entity_of_node(expr);
		GB_ASSERT(e != nullptr);
		if (e->kind != Entity_Constant) {
			return cg_find_symbol_from_entity(m, e);
		}
		value = e->Constant.value;
		GB_ASSERT(value.kind == ExactValue_Procedure);
	}
}

// NOTE(odin-tilde): write a union's tag for a constant value whose payload
// has variant type `vt` (tag value via union_variant_index_checked matches
// cg_const_union_tag; layout: tag sits at Union.variant_block_size).
gb_internal void cg_global_const_write_union_tag(cgModule *m, Type *ut, Type *vt, TB_Global *global, i64 offset) {
	GB_ASSERT(ut->kind == Type_Union);
	i64 tag_index = union_variant_index_checked(ut, vt);
	Type *tag_type = union_tag_type(ut);
	i64 tag_offset = ut->Union.variant_block_size;
	void *dst = tb_global_add_region(m->mod, global, offset+tag_offset, type_size_of(tag_type));
	switch (type_size_of(tag_type)) {
	case 1: *(u8  *)dst = cast(u8 )tag_index; break;
	case 2: *(u16 *)dst = cast(u16)tag_index; break;
	case 4: *(u32 *)dst = cast(u32)tag_index; break;
	case 8: *(u64 *)dst = cast(u64)tag_index; break;
	default: GB_PANIC("union tag size"); break;
	}
}

// The checker's cast of an enum value to a union keeps the ExactValue as
// that integer and retypes the expression as the union, so the variant is
// no longer tav.type. Recover it from the selector/ident entity, which
// still has the enum type. Tag 0 is nil for every union that is not
// UnionType_no_nil, so a missing tag makes the constant compare unequal
// to a runtime value of the same variant.
gb_internal Type *cg_const_union_variant_type(Ast *expr, Type *ut) {
	if (expr == nullptr) {
		return nullptr;
	}
	expr = unparen_expr(expr);
	Type *direct = type_of_expr(expr);
	if (direct != nullptr && union_is_variant_of(ut, direct)) {
		return direct;
	}

	Entity *e = nullptr;
	switch (expr->kind) {
	case Ast_ImplicitSelectorExpr:
		e = entity_of_node(expr->ImplicitSelectorExpr.selector);
		break;
	case Ast_Ident:
	case Ast_SelectorExpr:
		e = entity_of_node(expr);
		break;
	case Ast_CallExpr: {
		ast_node(ce, CallExpr, expr);
		if (ce->args.count == 1) {
			Type *at = type_of_expr(ce->args[0]);
			if (at != nullptr && union_is_variant_of(ut, at)) {
				return at;
			}
			Ast *arg = unparen_expr(ce->args[0]);
			if (arg->kind == Ast_ImplicitSelectorExpr) {
				e = entity_of_node(arg->ImplicitSelectorExpr.selector);
			} else {
				e = entity_of_node(arg);
			}
		}
		break;
	}
	}
	if (e != nullptr && e->type != nullptr && union_is_variant_of(ut, e->type)) {
		return e->type;
	}
	return nullptr;
}

gb_internal bool cg_global_const_add_region(cgModule *m, ExactValue const &value, Type *type, TB_Global *global, i64 offset) {
	// NOTE(odin-tilde): endian-different scalar types (u16be/u32be/...，如
	// IP6_Address :: distinct [8]u16be 与 DNS 头结构) are supported — the
	// scalar writers (cg_write_big_int_at_ptr, Float case below) byte-swap
	// for non-native endianness. Host is always little-endian here.
	GB_ASSERT(build_context.endian_kind == TargetEndian_Little);

	GB_ASSERT(global != nullptr);

	Type *bt = base_type(type);
	i64 size = type_size_of(type);
	if (value.kind == ExactValue_Invalid) {
		return false;
	}
	if (is_type_array(type) && value.kind == ExactValue_String && !is_type_u8(core_array_type(type))) {
		if (is_type_rune_array(type)) {
			i64 count = type->Array.count;
			Rune rune;
			isize rune_offset = 0;
			isize width = 1;
			String s = value.value_string;

			Rune *runes = cast(Rune *)tb_global_add_region(m->mod, global, offset, count*4);

			for (i64 i = 0; i < count && rune_offset < s.len; i++) {
				width = utf8_decode(s.text+rune_offset, s.len-rune_offset, &rune);
				runes[i] = rune;
				rune_offset += width;

			}
			GB_ASSERT(offset == s.len);
			return true;
		}
		Type *et = bt->Array.elem;
		i64 elem_size = type_size_of(et);

		for (i64 i = 0; i < bt->Array.count; i++) {
			cg_global_const_add_region(m, value, et, global, offset+(i * elem_size));
		}
		return true;
	} else if (is_type_u8_array(type) && value.kind == ExactValue_String) {
		u8 *dst = cast(u8 *)tb_global_add_region(m->mod, global, offset, size);
		gb_memcopy(dst, value.value_string.text, gb_min(value.value_string.len, size));
		return true;
	} else if (is_type_array(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_String &&
		value.kind != ExactValue_Compound) {

		Type *et = bt->Array.elem;
		i64 elem_size = type_size_of(et);

		for (i64 i = 0; i < bt->Array.count; i++) {
			cg_global_const_add_region(m, value, et, global, offset+(i * elem_size));
		}

		return true;
	} else if (is_type_matrix(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_Compound) {
		// NOTE(odin-tilde): scalar x identity diagonal spread, mirroring
		// lb_const_value; the integer constant is converted to the element
		// float type before writing. Everything goes into ONE region —
		// per-element regions would overflow TB_Global's object capacity
		// (a 4x4 matrix alone would need 20 objects).
		i64 row = bt->Matrix.row_count;
		i64 column = bt->Matrix.column_count;
		GB_ASSERT(row == column);

		Type *elem = bt->Matrix.elem;
		i64 elem_size = type_size_of(elem);

		ExactValue elem_value = value;
		if (value.kind == ExactValue_Integer && is_type_float(elem)) {
			elem_value = exact_value_float(big_int_to_f64(&value.value_integer));
		}

		u8 *dst = cast(u8 *)tb_global_add_region(m->mod, global, offset, size);
		gb_memset(dst, 0, size);
		for (i64 i = 0; i < row; i++) {
			i64 off = matrix_indices_to_offset(bt, i, i);
			void *res = dst + off*elem_size;
			if (elem_value.kind == ExactValue_Float) {
				f64 f = exact_value_to_f64(elem_value);
				switch (elem_size) {
				case 2: *(u16 *)res = f32_to_f16(cast(f32)f); break;
				case 4: *(f32 *)res = cast(f32)f;             break;
				case 8: *(f64 *)res = cast(f64)f;             break;
				}
			} else {
				GB_ASSERT(elem_value.kind == ExactValue_Integer);
				cg_write_big_int_at_ptr(res, &elem_value.value_integer, elem);
			}
		}

		return true;
	} else if (is_type_simd_vector(type) &&
		value.kind != ExactValue_Invalid &&
		value.kind != ExactValue_Compound) {

		// PATCH(odin-tilde): scalar splat constant — replicate the scalar
		// value into every lane of the vector's region
		Type *et = type->SimdVector.elem;
		i64 elem_size = type_size_of(et);

		for (i64 i = 0; i < type->SimdVector.count; i++) {
			cg_global_const_add_region(m, value, et, global, offset+(i * elem_size));
		}

		return true;
	}


	switch (value.kind) {
	case ExactValue_Bool:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			bool *res = cast(bool *)tb_global_add_region(m->mod, global, offset, size);
			*res = !!value.value_bool;
		}
		break;

	case ExactValue_Integer:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			void *res = tb_global_add_region(m->mod, global, offset, size);
			cg_write_big_int_at_ptr(res, &value.value_integer, type);
		}
		break;

	case ExactValue_Float:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			f64 f = exact_value_to_f64(value);
			void *res = tb_global_add_region(m->mod, global, offset, size);
			switch (size) {
			case 2: *(u16 *)res = f32_to_f16(cast(f32)f); break;
			case 4: *(f32 *)res = cast(f32)f;             break;
			case 8: *(f64 *)res = cast(f64)f;             break;
			}
			if (size > 1 && is_type_different_to_arch_endianness(type)) {
				u8 *b = cast(u8 *)res;
				for (i64 i = 0; i < size/2; i++) {
					u8 tmp = b[i];
					b[i] = b[size-1-i];
					b[size-1-i] = tmp;
				}
			}
		}
		break;

	case ExactValue_Pointer:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			void *res = tb_global_add_region(m->mod, global, offset, size);
			*(u64 *)res = exact_value_to_u64(value);
		}
		break;

	case ExactValue_String:
		if (is_type_array_like(type)) {
			GB_ASSERT(global != nullptr);
			void *data = tb_global_add_region(m->mod, global, offset, size);
			gb_memcopy(data, value.value_string.text, gb_min(value.value_string.len, size));
		} else {
			cg_global_const_string(m, value.value_string, type, global, offset);
		}
		break;

	case ExactValue_Typeid:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			void *dst = tb_global_add_region(m->mod, global, offset, size);
			u64 id = cg_typeid_as_u64(m, value.value_typeid);
			cg_write_uint_at_ptr(dst, id, t_typeid);
		}
		break;

	case ExactValue_Compound:
		{
			TB_Global *out_global = cg_global_const_comp_literal(m, type, value, global, offset);
			GB_ASSERT(out_global == global);
		}
		break;

	case ExactValue_Procedure:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			TB_Symbol *sym = cg_global_const_procedure_symbol(m, value);
			if (sym != nullptr) {
				tb_global_add_symbol_reloc(m->mod, global, offset, sym);
			} else {
				// Unspecialized polymorphic procedure: store nil (mirror LLVM)
				void *res = tb_global_add_region(m->mod, global, offset, size);
				*(u64 *)res = 0;
			}
		}
		break;
	case ExactValue_Complex:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			Complex128 c = {};
			if (value.value_complex) {
				c = *value.value_complex;
			}
			void *res = tb_global_add_region(m->mod, global, offset, size);
			switch (size) {
			case 4:
				((u16 *)res)[0] = f32_to_f16(cast(f32)c.real);
				((u16 *)res)[1] = f32_to_f16(cast(f32)c.imag);
				break;
			case 8:
				((f32 *)res)[0] = cast(f32)c.real;
				((f32 *)res)[1] = cast(f32)c.imag;
				break;
			case 16:
				((f64 *)res)[0] = cast(f64)c.real;
				((f64 *)res)[1] = cast(f64)c.imag;
				break;
			}
		}
		break;
	case ExactValue_Quaternion:
		{
			GB_ASSERT_MSG(!is_type_array_like(bt), "%s", type_to_string(type));
			// @QuaternionLayout
			Quaternion256 q = {};
			if (value.value_quaternion) {
				q = *value.value_quaternion;
			}
			void *res = tb_global_add_region(m->mod, global, offset, size);
			switch (size) {
			case 8:
				((u16 *)res)[0] = f32_to_f16(cast(f32)q.imag);
				((u16 *)res)[1] = f32_to_f16(cast(f32)q.jmag);
				((u16 *)res)[2] = f32_to_f16(cast(f32)q.kmag);
				((u16 *)res)[3] = f32_to_f16(cast(f32)q.real);
				break;
			case 16:
				((f32 *)res)[0] = cast(f32)q.imag;
				((f32 *)res)[1] = cast(f32)q.jmag;
				((f32 *)res)[2] = cast(f32)q.kmag;
				((f32 *)res)[3] = cast(f32)q.real;
				break;
			case 32:
				((f64 *)res)[0] = cast(f64)q.imag;
				((f64 *)res)[1] = cast(f64)q.jmag;
				((f64 *)res)[2] = cast(f64)q.kmag;
				((f64 *)res)[3] = cast(f64)q.real;
				break;
			}
		}
		break;
	default:
		GB_PANIC("%s", type_to_string(type));
		break;
	}
	return true;
}


// PATCH(odin-tilde): an integer constant assigned to a union (the enum
// value `.Invalid_Signature` stored in image.Error) must be written as the
// variant payload plus the variant tag. Writing the integer across the
// whole union leaves the tag at 0, which #shared_nil treats as nil, so
// `expected_error == err` fails even when both print as the same variant.
gb_internal bool cg_global_const_add_region_dst(cgModule *m, ExactValue const &value, Type *dst, Ast *expr, TB_Global *global, i64 offset) {
	Type *bt = base_type(dst);
	if (bt != nullptr && bt->kind == Type_Union && value.kind == ExactValue_Integer) {
		Type *vt = cg_const_union_variant_type(expr, bt);
		if (vt != nullptr) {
			i64 payload = exact_value_to_i64(value);
			if (bt->Union.kind == UnionType_shared_nil && payload == 0) {
				return true;
			}
			bool ok = cg_global_const_add_region(m, value, vt, global, offset);
			cg_global_const_write_union_tag(m, bt, vt, global, offset);
			return ok;
		}
	}
	return cg_global_const_add_region(m, value, dst, global, offset);
}

// PATCH(odin-tilde): constant storage for a bit_field (mirrors LLVM's
// lb_const_value_bit_field). Each named field is OR-ed into the backing
// storage at its bit offset; fields the literal leaves out stay zero. The
// bits are written as one little-endian stream, which is byte-identical
// to both of LLVM's layouts (single-integer backing, and array-of-integer
// backing where a field's bits continue into the next element).
// core/rexcode/isa/* (all 12 ISAs) is built on `Encoding_Flags ::
// bit_field` constants and used to panic the compiler before this existed.
gb_internal void cg_global_const_bit_field(cgModule *m, Type *type, Ast *value_compound, TB_Global *global, i64 offset) {
	ast_node(cl, CompoundLit, value_compound);
	Type *bt = base_type(type);
	i64 size = type_size_of(bt);
	u8 *bytes = cast(u8 *)tb_global_add_region(m->mod, global, offset, size);
	gb_zero_size(bytes, size);

	for (Ast *elem : cl->elems) {
		if (elem->kind != Ast_FieldValue) {
			continue;
		}
		ast_node(fv, FieldValue, elem);
		if (fv->value->tav.mode != Addressing_Constant) {
			continue;
		}
		Selection sel = lookup_field(bt, fv->field->Ident.interned, false);
		if (!sel.is_bit_field || sel.index.count != 1) {
			continue;
		}
		i64 index = sel.index[0];
		i64 bit_offset = bt->BitField.bit_offsets[index];
		i64 bit_size = bt->BitField.bit_sizes[index];
		u64 v = exact_value_to_u64(fv->value->tav.value);
		for (i64 k = 0; k < bit_size && k < 64; k++) {
			if ((v >> k) & 1u) {
				i64 bit = bit_offset + k;
				bytes[bit >> 3] |= cast(u8)(1u << (bit & 7));
			}
		}
	}
}

gb_internal TB_Global *cg_global_const_comp_literal(cgModule *m, Type *original_type, ExactValue const &value, TB_Global *global, i64 base_offset) {
	GB_ASSERT(value.kind == ExactValue_Compound);
	Ast *value_compound = value.value_compound;
	ast_node(cl, CompoundLit, value_compound);

	TEMPORARY_ALLOCATOR_GUARD();

	if (global == nullptr) {
		String name = cg_generated_name(m, nullptr, "complit");
		global = tb_global_create(m->mod, name.len, cast(char const *)name.text, cg_debug_type(m, original_type), TB_LINKAGE_PRIVATE);
		i64 size = type_size_of(original_type);
		i64 align = type_align_of(original_type);

		// READ ONLY?
		TB_ModuleSectionHandle section = 0;
		if (is_type_string(original_type) || is_type_cstring(original_type)) {
			section = tb_module_get_rdata(m->mod);
		} else {
			section = tb_module_get_data(m->mod);
		}

		if (cl->elems.count == 0) {
			// NOTE(odin-tilde): an empty compound literal for a union still
			// needs its tag written (the zeroed payload is already correct).
			Type *ut = base_type(original_type);
			isize rc = 0;
			if (ut->kind == Type_Union) {
				rc = cg_global_const_calculate_region_count(value, original_type);
			}
			tb_global_set_storage(m->mod, section, global, size, align, rc);
			if (ut->kind == Type_Union) {
				Type *vt = type_of_expr(value_compound);
				if (union_is_variant_of(ut, vt)) {
					cg_global_const_write_union_tag(m, ut, vt, global, base_offset);
				}
			}
			return global;
		}


		isize global_region_count = cg_global_const_calculate_region_count(value, original_type);
		tb_global_set_storage(m->mod, section, global, size, align, global_region_count);
	}

	if (cl->elems.count == 0) {
		// NOTE(odin-tilde): an empty compound literal for a union still needs
		// its tag written (the zeroed payload is already correct).
		Type *ut = base_type(original_type);
		if (ut->kind == Type_Union) {
			Type *vt = type_of_expr(value_compound);
			if (union_is_variant_of(ut, vt)) {
				cg_global_const_write_union_tag(m, ut, vt, global, base_offset);
			}
		}
		return global;
	}


	Type *bt = base_type(original_type);
	i64 bt_size = type_size_of(bt);

	switch (bt->kind) {
	case Type_Basic:
	case Type_Enum:
	case Type_Pointer:
	case Type_MultiPointer:
	case Type_Proc:
		// PATCH(odin-tilde): scalar destination handed a compound value —
		// the checker's bit_field-constant selector folding does this (see
		// the matching case in cg_global_const_calculate_region_count).
		// Write nothing; the zeroed storage matches LLVM's result.
		return global;

	case Type_BitField:
		// PATCH(odin-tilde): packed bit storage — see cg_global_const_bit_field.
		cg_global_const_bit_field(m, bt, value_compound, global, base_offset);
		return global;

	case Type_Struct:
		if (cl->elems[0]->kind == Ast_FieldValue) {
			isize elem_count = cl->elems.count;
			for (isize i = 0; i < elem_count; i++) {
				ast_node(fv, FieldValue, cl->elems[i]);
				InternedString name = fv->field->Ident.interned;

				TypeAndValue tav = fv->value->tav;
				GB_ASSERT(tav.mode != Addressing_Invalid);
				ExactValue value = tav.value;

				Selection sel = lookup_field(bt, name, false);
				GB_ASSERT(!sel.indirect);

				if (!cg_is_nested_possibly_constant(bt, sel, fv->value)) {
					continue;
				}

				i64 offset = type_offset_of_from_selection(bt, sel);
				cg_global_const_add_region_dst(m, value, sel.entity->type, fv->value, global, base_offset+offset);
			}
		} else {
			for_array(i, cl->elems) {
				i64 field_index = i;
				Ast *elem = cl->elems[i];
				TypeAndValue tav = elem->tav;
				Entity *f = bt->Struct.fields[field_index];
				if (!cg_elem_type_can_be_constant(f->type)) {
					continue;
				}

				i64 offset = bt->Struct.offsets[field_index];

				ExactValue value = {};
				if (tav.mode != Addressing_Invalid) {
					value = tav.value;
				}
				cg_global_const_add_region_dst(m, value, f->type, elem, global, base_offset+offset);
			}
		}
		return global;

	case Type_Array:
	case Type_EnumeratedArray:
	case Type_SimdVector:
		if (cl->elems[0]->kind == Ast_FieldValue) {
			Type *et = base_array_type(bt);
			i64 elem_size = type_size_of(et);
			for (Ast *elem : cl->elems) {
				ast_node(fv, FieldValue, elem);

				ExactValue const &value = fv->value->tav.value;

				if (is_ast_range(fv->field)) {
					ast_node(ie, BinaryExpr, fv->field);
					TypeAndValue lo_tav = ie->left->tav;
					TypeAndValue hi_tav = ie->right->tav;
					GB_ASSERT(lo_tav.mode == Addressing_Constant);
					GB_ASSERT(hi_tav.mode == Addressing_Constant);

					TokenKind op = ie->op.kind;
					i64 lo = exact_value_to_i64(lo_tav.value);
					i64 hi = exact_value_to_i64(hi_tav.value);
					if (op != Token_RangeHalf) {
						hi += 1;
					}

					for (i64 i = lo; i < hi; i++) {
						i64 offset = i * elem_size;
						cg_global_const_add_region_dst(m, value, et, fv->value, global, base_offset+offset);
					}
				} else {
					TypeAndValue index_tav = fv->field->tav;
					GB_ASSERT(index_tav.mode == Addressing_Constant);
					i64 i = exact_value_to_i64(index_tav.value);
					i64 offset = i * elem_size;
					cg_global_const_add_region_dst(m, value, et, fv->value, global, base_offset+offset);
				}
			}
		} else {
			Type *et = base_array_type(bt);
			i64 elem_size = type_size_of(et);
			i64 offset = 0;
			for (Ast *elem : cl->elems) {
				ExactValue const &value = elem->tav.value;
				cg_global_const_add_region_dst(m, value, et, elem, global, base_offset+offset);
				offset += elem_size;
			}
		}

		return global;

	case Type_BitSet:
		if (bt_size > 0) {
			BigInt bits = {};
			BigInt one = {};
			big_int_from_u64(&one, 1);

			for_array(i, cl->elems) {
				Ast *e = cl->elems[i];
				GB_ASSERT(e->kind != Ast_FieldValue);

				TypeAndValue tav = e->tav;
				if (tav.mode != Addressing_Constant) {
					continue;
				}
				GB_ASSERT(tav.value.kind == ExactValue_Integer);
				i64 v = big_int_to_i64(&tav.value.value_integer);
				i64 lower = bt->BitSet.lower;
				u64 index = cast(u64)(v-lower);
				BigInt bit = {};
				big_int_from_u64(&bit, index);
				big_int_shl(&bit, &one, &bit);
				big_int_or(&bits, &bits, &bit);
			}

			void *dst = tb_global_add_region(m->mod, global, base_offset, bt_size);
			cg_write_big_int_at_ptr(dst, &bits, original_type);
		}
		return global;

	case Type_Matrix:
		GB_PANIC("TODO(bill): constant compound literal for %s", type_to_string(original_type));
		break;

	case Type_Slice:
		{
			i64 count = gb_max(cl->elems.count, cl->max_count);
			Type *elem = bt->Slice.elem;
			Type *t = alloc_type_array(elem, count);
			TB_Global *backing_array = cg_global_const_comp_literal(m, t, value, nullptr, 0);

			tb_global_add_symbol_reloc(m->mod, global, base_offset+0, cast(TB_Symbol *)backing_array);

			void *len_ptr = tb_global_add_region(m->mod, global, base_offset+build_context.int_size, build_context.int_size);
			cg_write_int_at_ptr(len_ptr, count, t_int);
		}
		return global;

	case Type_Union:
		{
			// NOTE(odin-tilde): a union constant carries a value of one of
			// its variant types (mirror lb_const_value's union handling):
			// write the payload at offset 0, then the tag after the variant
			// block.
			Type *vt = type_of_expr(value_compound);
			if (union_is_variant_of(bt, vt)) {
				TB_Global *out = cg_global_const_comp_literal(m, vt, value, global, base_offset);
				GB_ASSERT(out == global);
				cg_global_const_write_union_tag(m, bt, vt, global, base_offset);
			}
			// else: nil union constant — payload and tag stay zero.
		}
		return global;
	}

	GB_PANIC("TODO(bill): constant compound literal for %s", type_to_string(original_type));
	return nullptr;
}


gb_internal cgValue cg_const_value(cgProcedure *p, Type *type, ExactValue const &value) {
	GB_ASSERT(p != nullptr);
	TB_Node *node = nullptr;

	if (is_type_untyped(type)) {
		// TODO(bill): THIS IS A COMPLETE HACK, WHY DOES THIS NOT A TYPE?
		GB_ASSERT(type->kind == Type_Basic);
		switch (type->Basic.kind) {
		case Basic_UntypedBool:
			type = t_bool;
			break;
		case Basic_UntypedInteger:
			type = t_i64;
			break;
		case Basic_UntypedFloat:
			type = t_f64;
			break;
		case Basic_UntypedComplex:
			type = t_complex128;
			break;
		case Basic_UntypedQuaternion:
			type = t_quaternion256;
			break;
		case Basic_UntypedString:
			type = t_string;
			break;
		case Basic_UntypedRune:
			type = t_rune;
			break;
		case Basic_UntypedNil:
		case Basic_UntypedUninit:
			return cg_value(cast(TB_Node *)nullptr, type);
		}
	}
	TB_DataType dt = cg_data_type(type);

	// PATCH(odin-tilde): scalar splat constant of #simd type — replicate the
	// scalar constant into every lane of a temporary local (vectors live in
	// memory in this backend)
	if (is_type_simd_vector(type) &&
	    value.kind != ExactValue_Invalid &&
	    value.kind != ExactValue_Compound) {
		Type *bt = base_type(type);
		Type *et = bt->SimdVector.elem;
		i64 count = bt->SimdVector.count;
		cgValue ev = cg_const_value(p, et, value);
		cgAddr tmp = cg_add_local(p, type, nullptr, true);
		cgValue base = cg_value(cg_addr_get_ptr(p, tmp).node, alloc_type_pointer(et));
		for (i64 i = 0; i < count; i++) {
			cgValue ep = cg_emit_ptr_offset(p, base, cg_value(tb_inst_uint(p->func, TB_TYPE_INT, cast(u64)i), t_int));
			cg_emit_store(p, ep, ev);
		}
		return cg_addr_load(p, tmp);
	}

	// PATCH(odin-tilde): scalar constant of matrix type — diagonal spread
	// (scalar x identity), mirroring lb_const_value; e.g. `mat = 1` in
	// tests/core/encoding/cbor.
	if (is_type_matrix(type) &&
	    value.kind != ExactValue_Invalid &&
	    value.kind != ExactValue_Compound) {
		Type *bt = base_type(type);
		i64 row = bt->Matrix.row_count;
		i64 column = bt->Matrix.column_count;
		GB_ASSERT(row == column);
		Type *et = bt->Matrix.elem;
		cgValue ev = cg_const_value(p, et, value);
		cgAddr tmp = cg_add_local(p, type, nullptr, true);
		cgValue base = cg_value(cg_addr_get_ptr(p, tmp).node, alloc_type_pointer(et));
		for (i64 i = 0; i < row; i++) {
			i64 off = matrix_indices_to_offset(type, i, i);
			cgValue ep = cg_emit_ptr_offset(p, base, cg_value(tb_inst_uint(p->func, TB_TYPE_INT, cast(u64)off), t_int));
			cg_emit_store(p, ep, ev);
		}
		return cg_addr_load(p, tmp);
	}

	// PATCH(odin-tilde): scalar splat constant of array type (mirrors
	// lb_const_array_spread) — in array arithmetic the checker types a scalar
	// operand constant as the whole array (e.g. the `2` in `x / 2` where
	// x: [3]f32 has type [3]f32 with value Integer(2)); replicate the scalar
	// into every element instead of writing the integer's raw bytes into an
	// aggregate rodata blob.
	if (is_type_array(type) &&
	    value.kind != ExactValue_Invalid &&
	    value.kind != ExactValue_String &&
	    value.kind != ExactValue_Compound) {
		Type *bt = base_type(type);
		Type *et = bt->Array.elem;
		i64 count = bt->Array.count;
		cgValue ev = cg_const_value(p, et, value);
		cgAddr tmp = cg_add_local(p, type, nullptr, true);
		cgValue base = cg_value(cg_addr_get_ptr(p, tmp).node, alloc_type_pointer(et));
		for (i64 i = 0; i < count; i++) {
			cgValue ep = cg_emit_ptr_offset(p, base, cg_value(tb_inst_uint(p->func, TB_TYPE_INT, cast(u64)i), t_int));
			cg_emit_store(p, ep, ev);
		}
		return cg_addr_load(p, tmp);
	}

	switch (value.kind) {
	case ExactValue_Invalid:
		return cg_const_nil(p, type);

	case ExactValue_Typeid:
		return cg_typeid(p, value.value_typeid);

	case ExactValue_Procedure:
		{
			// NOTE(odin-tilde): follow Entity_Constant chains like
			// lb_const_value does (e.g. `foo :: bar` aliases).
			ExactValue proc_value = value;
			for (;;) {
				Ast *expr = unparen_expr(proc_value.value_procedure);
				if (expr->kind == Ast_ProcLit) {
					cgProcedure *anon = cg_procedure_generate_anonymous(p->module, expr, p);
					TB_Node *ptr = tb_inst_get_symbol_address(p->func, anon->symbol);
					// NOTE(odin-tilde): the target type may be a named/distinct
					// alias of the proc type (e.g. http.Handler); the node is
					// an untyped symbol address either way.
					GB_ASSERT(is_type_proc(type) && is_type_proc(anon->type));
					return cg_value(ptr, type);
				}

				Entity *e = entity_of_node(expr);
				if (e == nullptr) {
					break;
				}
				if (e->kind != Entity_Constant) {
					TB_Symbol *found = cg_find_symbol_from_entity(p->module, e);
					GB_ASSERT_MSG(found != nullptr, "could not find '%.*s'", LIT(e->token.string));
					TB_Node *ptr = tb_inst_get_symbol_address(p->func, found);
					GB_ASSERT(type != nullptr);
					GB_ASSERT(is_type_proc(type) && is_type_proc(e->type));
					return cg_value(ptr, type);
				}
				proc_value = e->Constant.value;
				GB_ASSERT(proc_value.kind == ExactValue_Procedure);
			}

			GB_PANIC("TODO(bill): cg_const_value ExactValue_Procedure %s", expr_to_string(unparen_expr(value.value_procedure)));
		}
		break;
	}

	switch (value.kind) {
	case ExactValue_Bool:
		GB_ASSERT(!TB_IS_VOID_TYPE(dt));
		return cg_value(tb_inst_uint(p->func, dt, value.value_bool), type);

	case ExactValue_Integer:
		if (is_type_float(type)) {
			// PATCH(odin-tilde): an untyped integer constant in a float context
			// (e.g. the `2` in `x / 2` where x: [3]f32) keeps ExactValue_Integer
			// with a float type — emit a float constant rather than an integer
			// constant node whose bits get reinterpreted (2 -> 2.8e-45).
			f64 f = big_int_to_f64(&value.value_integer);
			if (type_size_of(type) == 8) {
				return cg_value(tb_inst_float64(p->func, f), type);
			}
			return cg_value(tb_inst_float32(p->func, cast(f32)f), type);
		}
		if (TB_IS_VOID_TYPE(dt)) {
			// NOTE(odin-tilde): integer constant with an aggregate type
			// (e.g. a u16 magic transmuted to [2]u8 in compress): the value
			// cannot be a single TB node, so materialize it into rodata and
			// hand back its address (same idiom as ExactValue_Compound).
			cgModule *m = p->module;
			String name = cg_generated_name(m, p, "aggint");
			TB_Global *g = tb_global_create(m->mod, name.len, cast(char const *)name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
			i64 size = type_size_of(type);
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), g, size, type_align_of(type), 1);
			void *data = tb_global_add_region(m->mod, g, 0, size);
			cg_write_big_int_at_ptr(data, &value.value_integer, type);
			TB_Node *s = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)g);
			return cg_lvalue_addr(s, type);
		}
		GB_ASSERT_MSG(!TB_IS_VOID_TYPE(dt), "type %s", type_to_string(type));
		// GB_ASSERT(dt.raw != TB_TYPE_I128.raw);
		if (is_type_unsigned(type)) {
			u64 i = 0;
			if (value.kind == ExactValue_Integer && value.value_integer.sign) {
				i = exact_value_to_i64(value);
			} else {
				i = exact_value_to_u64(value);
			}
			if (is_type_different_to_arch_endianness(type)) {
				// NOTE(odin-tilde): foreign-endian scalars live in registers
				// in byte-swapped form (a raw load of BE memory already yields
				// the swapped representation), so an immediate constant must
				// be emitted swapped as well — otherwise e.g. the TZif magic
				// check `v1_hdr.magic != u32be(0x545A6966)` compares a swapped
				// load against an unswapped constant and always fires.
				i = cg_host_bswap(i, type_size_of(type));
			}
			return cg_value(tb_inst_uint(p->func, dt, i), type);
		} else {
			i64 i = exact_value_to_i64(value);
			if (is_type_different_to_arch_endianness(type)) {
				// see note above
				i = cast(i64)cg_host_bswap(cast(u64)i, type_size_of(type));
			}
			return cg_value(tb_inst_sint(p->func, dt, i), type);
		}
		break;

	case ExactValue_Float:
		GB_ASSERT(!TB_IS_VOID_TYPE(dt));
		GB_ASSERT(!is_type_different_to_arch_endianness(type));
		{
			f64 f = exact_value_to_f64(value);
			if (dt.raw == TB_TYPE_F16.raw) {
				// NOTE(odin-tilde): f16 is an I16 bit pattern; fold the
				// constant host-side (same as composite constants below).
				u16 u = f32_to_f16(cast(f32)f);
				return cg_value(tb_inst_uint(p->func, dt, u), type);
			}
			if (type_size_of(type) == 8) {
				return cg_value(tb_inst_float64(p->func, f), type);
			} else {
				return cg_value(tb_inst_float32(p->func, cast(f32)f), type);
			}
		}
		break;

	case ExactValue_String:
		{
			// NOTE(odin-tilde): a string constant may also be typed []u8
			// (constant `[]u8("...")` conversion, seen in compress and
			// sys/posix) — a slice is layout identical to a string
			// {ptr, len}, so it shares the u8 path below.
			Type *bt_str = base_type(type);
			bool is_slice = bt_str->kind == Type_Slice;
			GB_ASSERT(is_type_string(type) || is_slice);
			cgModule *m = p->module;

			String str = value.value_string;

			// Same null data pointer as LLVM for empty string constants.
			if (str.len == 0 && !is_type_cstring(type) && !is_type_cstring16(type)) {
				String str_name = cg_generated_name(m, p, "str");
				TB_Global *str_global = tb_global_create(m->mod, str_name.len, cast(char const *)str_name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
				tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), str_global, type_size_of(type), type_align_of(type), 2);
				void *ptr_slot = tb_global_add_region(m->mod, str_global, 0, build_context.ptr_size);
				cg_write_uint_at_ptr(ptr_slot, 0, t_uintptr);
				void *len_ptr = tb_global_add_region(m->mod, str_global, build_context.int_size, build_context.int_size);
				cg_write_int_at_ptr(len_ptr, 0, t_int);
				TB_Node *s = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)str_global);
				return cg_lvalue_addr(s, type);
			}

			// NOTE(odin-tilde): string16/cstring16 constants need UTF-16
			// element data (mirrors lb_const_value); the u8 path below is
			// string/cstring only.
			if (is_type_string16(type) || is_type_cstring16(type)) {
				TEMPORARY_ALLOCATOR_GUARD();
				String16 s16 = string_to_string16(temporary_allocator(), str);

				String name = cg_generated_name(m, p, "csb16");
				TB_Global *cstr_global = tb_global_create(m->mod, name.len, cast(char const *)name.text, nullptr, TB_LINKAGE_PRIVATE);

				i64 size = (s16.len+1)*2;
				tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), cstr_global, size, 2, 1);
				u8 *data = cast(u8 *)tb_global_add_region(m->mod, cstr_global, 0, size);
				gb_memcopy(data, s16.text, s16.len*2);
				data[s16.len*2+0] = 0;
				data[s16.len*2+1] = 0;

				if (is_type_cstring16(type)) {
					cgValue s = cg_value(cstr_global, type);
					return cg_flatten_value(p, s);
				}

				String str_name = cg_generated_name(m, p, "str");
				TB_Global *str_global = tb_global_create(m->mod, str_name.len, cast(char const *)str_name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
				tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), str_global, type_size_of(type), type_align_of(type), 2);

				tb_global_add_symbol_reloc(m->mod, str_global, 0, cast(TB_Symbol *)cstr_global);
				void *len_ptr = tb_global_add_region(m->mod, str_global, build_context.int_size, build_context.int_size);
				cg_write_int_at_ptr(len_ptr, s16.len, t_int);

				TB_Node *s = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)str_global);
				return cg_lvalue_addr(s, type);
			}

			String name = cg_generated_name(m, p, "csb");
			TB_Global *cstr_global = tb_global_create(m->mod, name.len, cast(char const *)name.text, nullptr, TB_LINKAGE_PRIVATE);

			i64 size = str.len+1;
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), cstr_global, size, cg_const_string_data_align(type), 1);
			u8 *data = cast(u8 *)tb_global_add_region(m->mod, cstr_global, 0, size);
			gb_memcopy(data, str.text, str.len);
			data[str.len] = 0;

			if (is_type_cstring(type)) {
				cgValue s = cg_value(cstr_global, type);
				return cg_flatten_value(p, s);
			}

			String str_name = cg_generated_name(m, p, "str");
			TB_Global *str_global = tb_global_create(m->mod, str_name.len, cast(char const *)str_name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), str_global, type_size_of(type), type_align_of(type), 2);

				tb_global_add_symbol_reloc(m->mod, str_global, 0, cast(TB_Symbol *)cstr_global);
				void *len_ptr = tb_global_add_region(m->mod, str_global, build_context.int_size, build_context.int_size);
				cg_write_int_at_ptr(len_ptr, cg_const_string_elem_len(str, type), t_int);

			TB_Node *s = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)str_global);
			return cg_lvalue_addr(s, type);

		}

	case ExactValue_Complex:
	case ExactValue_Quaternion:
		{
			// NOTE(odin-tilde): no single TB node can hold these; write the
			// value into a rodata global and hand back its address (same
			// idiom as ExactValue_Compound).
			cgModule *m = p->module;
			String name = cg_generated_name(m, p, "cq");
			TB_Global *g = tb_global_create(m->mod, name.len, cast(char const *)name.text, cg_debug_type(m, type), TB_LINKAGE_PRIVATE);
			tb_global_set_storage(m->mod, tb_module_get_rdata(m->mod), g, type_size_of(type), type_align_of(type), 1);
			cg_global_const_add_region(m, value, type, g, 0);
			TB_Node *s = tb_inst_get_symbol_address(p->func, cast(TB_Symbol *)g);
			return cg_lvalue_addr(s, type);
		}

	case ExactValue_Pointer:
		return cg_value(tb_inst_uint(p->func, dt, exact_value_to_u64(value)), type);

	case ExactValue_Compound:
		{
			TB_Symbol *symbol = cast(TB_Symbol *)cg_global_const_comp_literal(p->module, type, value, nullptr, 0);
			TB_Node *node = tb_inst_get_symbol_address(p->func, symbol);
			return cg_lvalue_addr(node, type);
		}
		break;
	}


	GB_ASSERT_MSG(node != nullptr, "cg_const_value: unhandled value kind %d for type %s", value.kind, type_to_string(type));
	return cg_value(node, type);
}

gb_internal cgValue cg_const_int(cgProcedure *p, Type *type, i64 i) {
	return cg_const_value(p, type, exact_value_i64(i));
}
gb_internal cgValue cg_const_bool(cgProcedure *p, Type *type, bool v) {
	return cg_value(tb_inst_bool(p->func, v), type);
}

gb_internal cgValue cg_const_string(cgProcedure *p, Type *type, String const &str) {
	return cg_const_value(p, type, exact_value_string(str));
}

gb_internal cgValue cg_const_union_tag(cgProcedure *p, Type *u, Type *v) {
	return cg_const_value(p, union_tag_type(u), exact_value_i64(union_variant_index_checked(u, v)));
}

