from pathlib import Path

def replace_once(path: Path, old: str, new: str):
    txt = path.read_text()
    cnt = txt.count(old)
    if cnt != 1:
        raise RuntimeError(f"{path}: expected 1 match, got {cnt} for:\n{old[:160]}")
    path.write_text(txt.replace(old, new, 1))

priv = Path("mesa-26.2.5/src/compiler/air/air_private.h")
replace_once(
    priv,
    """   /* outputs, in the order of the returned struct's fields */
   unsigned num_outputs;
   struct {
      unsigned location;      /* gl_varying_slot or gl_frag_result */
      unsigned index;         /* dual-source index */
      nir_variable *var;
   } *outputs;""",
    """   /* outputs, in the order of the returned struct's fields */
   unsigned num_outputs;
   struct {
      unsigned location;      /* gl_varying_slot or gl_frag_result */
      unsigned index;         /* dual-source index */
      int predicate;          /* air.function_constant global on air.render_target, or -1 */
      bool disabled;
      nir_variable *var;
   } *outputs;"""
)

replace_once(
    priv,
    """   struct air_computed_location {
      unsigned param;        /* c->params[param] */
      int global;            /* the index: c->m->globals[global] */
      int predicate;         /* the argument's air.function_constant global, or -1 */
      unsigned resource;     /* c->info->resources[resource] */
   } computed_locations[192];  /* (VideoToolbox's VTMTSComputeFunction has more than 32) */""",
    """   struct air_computed_location {
      unsigned param;        /* c->params[param] */
      int global;            /* the index: c->m->globals[global] */
      int predicate;         /* the argument's air.function_constant global, or -1 */
      unsigned resource;     /* c->info->resources[resource] */
   } computed_locations[192];  /* (VideoToolbox's VTMTSComputeFunction has more than 32) */
   struct air_gated_fbfetch {
      unsigned param;        /* c->params[param] */
      unsigned rt;           /* render target index n */
      int predicate;         /* air.function_constant global on [[color(n)]], or -1 */
      unsigned comps;
      unsigned bits;
      nir_intrinsic_instr *load;
   } gated_fbfetch[16];
   unsigned num_gated_fbfetch;"""
)

a2n = Path("mesa-26.2.5/src/compiler/air/air_to_nir.c")
replace_once(
    a2n,
    """      nir_def *fetched = nir_load_output(&c->b, 4, 32, nir_imm_int(&c->b, 0),
                                         .dest_type = nir_type_float32,
                                         .io_semantics = sem);
      unsigned want = air_nir_components(t);
      if (want < 4)
         fetched = nir_trim_vector(&c->b, fetched, want);
      if (bits == 16)
         fetched = nir_f2f16(&c->b, fetched);""",
    """      nir_def *raw_fetched = nir_load_output(&c->b, 4, 32, nir_imm_int(&c->b, 0),
                                             .dest_type = nir_type_float32,
                                             .io_semantics = sem);
      nir_def *fetched = raw_fetched;
      unsigned want = air_nir_components(t);
      if (want < 4)
         fetched = nir_trim_vector(&c->b, fetched, want);
      if (bits == 16)
         fetched = nir_f2f16(&c->b, fetched);
      int fb_pred = md_op_global(c->m, md_key_node(node, "air.function_constant"), 0);
      if (fb_pred >= 0 && c->num_gated_fbfetch < ARRAY_SIZE(c->gated_fbfetch)) {
         c->gated_fbfetch[c->num_gated_fbfetch++] = (struct air_gated_fbfetch) {
            .param = param,
            .rt = (unsigned)n,
            .predicate = fb_pred,
            .comps = want,
            .bits = bits,
            .load = nir_instr_as_intrinsic(nir_def_instr(raw_fetched)),
         };
      }"""
)

replace_once(
    a2n,
    """   c->outputs[field].location = location;
   c->outputs[field].index = index;
   c->outputs[field].var = var;""",
    """   c->outputs[field].location = location;
   c->outputs[field].index = index;
   c->outputs[field].predicate =
      (rt >= 0) ? md_op_global(c->m, md_key_node(node, "air.function_constant"), 0) : -1;
   c->outputs[field].disabled = false;
   c->outputs[field].var = var;"""
)

replace_once(
    a2n,
    """         if (!v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA ||
             nir_def_instr(v->elems[i]->def)->type == nir_instr_type_undef)
            continue; /* a field left undef is a target nothing writes */""",
    """         if (c->outputs[i].disabled ||
             !v->elems[i] || v->elems[i]->kind != AIR_VAL_SSA ||
             nir_def_instr(v->elems[i]->def)->type == nir_instr_type_undef)
            continue; /* a field left undef or gated off is a target nothing writes */"""
)

replace_once(
    a2n,
    """      r->index = (unsigned)gpl->bits;
      c->params[l->param]->ptr.binding = (unsigned)gpl->bits;
   }
   return true;
}

static void
run_static_initializers(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const struct air_function *f = c->m->functions[i];
      if (f->is_declaration || !f->section || strcmp(f->section, "air.static_init"))
         continue;
      if (f->num_args) {
         air_error(c, "interface: a static initializer with arguments");
         return;
      }
      if (f->num_blocks != 1) {
         /* A static initializer with branches cannot be translated in place:
          * the CFG walk owns the impl's start block, so running it a second
          * time in the same impl would map two AIR blocks onto it. It becomes
          * a nir_function instead and the entry point calls it, which is the
          * machinery a call of another function in the module already uses,
          * and nir_inline_functions folds it back in afterwards. The globals
          * it writes are at the offsets plan_globals decided, which is one
          * plan for the whole module, so the callee's stores and the entry
          * point's loads reach the same scratch.
          *
          * These are the GL-on-Metal fragment shaders, whose initializer
          * decides 58 function constants and has a switch in it -- which is
          * also why this could not be reached before the reader learnt to read
          * one.
          */
         nir_function *fn = translate_callee(c, f, NULL, NULL);
         if (!fn)
            return;   /* translate_callee has said why */
         nir_builder_instr_insert(&c->b, &nir_call_instr_create(c->nir, fn)->instr);
         continue;
      }""",
    """      r->index = (unsigned)gpl->bits;
      c->params[l->param]->ptr.binding = (unsigned)gpl->bits;
   }

   if (c->nir->info.stage == MESA_SHADER_FRAGMENT) {
      bool any_rt_disabled = false;
      for (unsigned i = 0; i < c->num_outputs; i++) {
         const struct air_global_plan *opred =
            folded_global(c, c->outputs[i].predicate);
         if (opred && opred->bits == 0) {
            c->outputs[i].disabled = true;
            any_rt_disabled = true;
         }
      }
      if (any_rt_disabled) {
         unsigned max_rt = 0;
         for (unsigned i = 0; i < c->num_outputs; i++) {
            if (!c->outputs[i].disabled &&
                c->outputs[i].location >= FRAG_RESULT_DATA0 &&
                c->outputs[i].location <= FRAG_RESULT_DATA7) {
               unsigned n = c->outputs[i].location - FRAG_RESULT_DATA0;
               max_rt = MAX2(max_rt, n + 1);
            }
         }
         c->info->num_render_targets = max_rt;
      }

      for (unsigned i = 0; i < c->num_gated_fbfetch; i++) {
         const struct air_gated_fbfetch *gf = &c->gated_fbfetch[i];
         const struct air_global_plan *ipred =
            folded_global(c, gf->predicate);
         if (ipred && ipred->bits == 0) {
            nir_def *u4 = nir_undef(&c->b, 4, 32);
            nir_def_rewrite_uses(&gf->load->def, u4);
            nir_instr_remove(&gf->load->instr);
            c->params[gf->param]->def = nir_undef(&c->b, gf->comps, gf->bits);
            c->info->fbfetch_targets &= ~(1u << gf->rt);
            c->nir->info.outputs_read &= ~BITFIELD64_BIT(FRAG_RESULT_DATA0 + gf->rt);
         }
      }
      if (c->info->fbfetch_targets == 0) {
         c->nir->info.fs.uses_fbfetch_output = false;
         c->nir->info.fs.fbfetch_coherent = false;
      }
   }

   return true;
}

static void
fold_static_init_impl(struct air_ctx *c, nir_function_impl *impl)
{
   if (!impl)
      return;
   nir_shader *tmp = nir_shader_create(c->mem_ctx, c->nir->info.stage,
                                       c->nir->options, NULL);
   nir_function *tfn = nir_function_create(tmp, "air_static_init_fold");
   tfn->impl = nir_function_impl_clone(tmp, impl);
   tfn->impl->function = tfn;
   tfn->is_entrypoint = true;

   nir_lower_goto_ifs(tmp);
   NIR_PASS(_, tmp, nir_lower_returns);
   NIR_PASS(_, tmp, nir_lower_variable_initializers, nir_var_function_temp);
   NIR_PASS(_, tmp, nir_split_var_copies);
   NIR_PASS(_, tmp, nir_lower_var_copies);
   NIR_PASS(_, tmp, nir_lower_vars_to_ssa);
   static const nir_opt_peephole_select_options ps_opts = {
      .limit = 64,
      .indirect_load_ok = true,
      .expensive_alu_ok = true,
      .discard_ok = true,
   };
   for (unsigned iter = 0; iter < 6; iter++) {
      bool progress = false;
      NIR_PASS(progress, tmp, nir_opt_copy_prop);
      NIR_PASS(progress, tmp, nir_opt_constant_folding);
      NIR_PASS(progress, tmp, nir_opt_algebraic);
      NIR_PASS(progress, tmp, nir_opt_if, 0);
      NIR_PASS(progress, tmp, nir_opt_dead_cf);
      NIR_PASS(progress, tmp, nir_opt_peephole_select, &ps_opts);
      NIR_PASS(progress, tmp, nir_opt_dce);
      if (!progress)
         break;
   }

   foreach_list_typed(nir_cf_node, cf, node, &tfn->impl->body) {
      if (cf->type != nir_cf_node_block)
         continue;
      nir_block *blk = nir_cf_node_as_block(cf);
      nir_foreach_instr(instr, blk) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic != nir_intrinsic_store_scratch)
            continue;
         if (intr->src[0].ssa->num_components != 1 ||
             !nir_src_is_const(intr->src[0]) ||
             !nir_src_is_const(intr->src[1]))
            continue;
         uint32_t off = nir_src_as_uint(intr->src[1]);
         for (unsigned g = 0; g < c->m->num_globals; g++) {
            struct air_global_plan *gpl = &c->global_plan[g];
            if (gpl->fold && !gpl->known &&
                gpl->class == AIR_PTR_SCRATCH && gpl->has_offset &&
                gpl->offset == off) {
               gpl->known = true;
               gpl->bit_size = intr->src[0].ssa->bit_size;
               gpl->bits = nir_src_as_uint(intr->src[0]);
               break;
            }
         }
      }
   }
   ralloc_free(tmp);
}

static void
run_static_initializers(struct air_ctx *c)
{
   for (unsigned i = 0; i < c->m->num_functions; i++) {
      const struct air_function *f = c->m->functions[i];
      if (f->is_declaration || !f->section || strcmp(f->section, "air.static_init"))
         continue;
      if (f->num_args) {
         air_error(c, "interface: a static initializer with arguments");
         return;
      }
      if (f->num_blocks != 1) {
         /* A static initializer with branches cannot be translated in place:
          * the CFG walk owns the impl's start block, so running it a second
          * time in the same impl would map two AIR blocks onto it. It becomes
          * a nir_function instead and the entry point calls it, which is the
          * machinery a call of another function in the module already uses,
          * and nir_inline_functions folds it back in afterwards. The globals
          * it writes are at the offsets plan_globals decided, which is one
          * plan for the whole module, so the callee's stores and the entry
          * point's loads reach the same scratch.
          *
          * These are the GL-on-Metal fragment shaders, whose initializer
          * decides 58 function constants and has a switch in it -- which is
          * also why this could not be reached before the reader learnt to read
          * one.
          */
         nir_function *fn = translate_callee(c, f, NULL, NULL);
         if (!fn)
            return;   /* translate_callee has said why */
         fold_static_init_impl(c, fn->impl);
         nir_builder_instr_insert(&c->b, &nir_call_instr_create(c->nir, fn)->instr);
         continue;
      }"""
)

replace_once(
    a2n,
    """      NIR_PASS(_, c.nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, c.nir, nir_opt_dce);
   }

   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));""",
    """      NIR_PASS(_, c.nir, nir_lower_vars_to_ssa);
   }

   NIR_PASS(_, c.nir, nir_opt_copy_prop);
   NIR_PASS(_, c.nir, nir_opt_constant_folding);
   NIR_PASS(_, c.nir, nir_opt_dce);
   if (c.nir->info.stage == MESA_SHADER_FRAGMENT) {
      NIR_PASS(_, c.nir, nir_remove_dead_variables, nir_var_shader_out, NULL);
   }

   nir_index_ssa_defs(nir_shader_get_entrypoint(c.nir));"""
)
print("Patched air_private.h and air_to_nir.c cleanly!")
