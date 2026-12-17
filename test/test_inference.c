#include "../lang/parse.h"
#include "../lang/types/builtins.h"
#include "../lang/types/freshen_map.h"
#include "../lang/types/inference.h"
#include "../lang/types/subst_table.h"
#include "../lang/types/type.h"
#include "../lang/types/type_ser.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void infer_final(Ast *ast, const Solution *solved, TICtx *ctx);

static int tests_passed = 0;
static int tests_failed = 0;

static void start_test(const char *test_name, int line) {
  fprintf(stderr, "\n[%s:%d]\n", test_name, line);
}

static void pass(const char *test_name) {
  fprintf(stderr, "✅ %s\n", test_name);
  tests_passed++;
}

static void assert_true(bool ok, const char *test_name, const char *fmt, ...) {
  if (ok) {
    pass(test_name);
    return;
  }

  va_list args;
  fprintf(stderr, "❌ %s: ", test_name);
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fprintf(stderr, "\n");
  tests_failed++;
}

static int count_constraints(TICtx *ctx) {
  int count = 0;
  for (Constraint *c = ctx->constraints; c != NULL; c = c->next) {
    count++;
  }
  return count;
}

static int count_scheme_vars(TypeList *vars) {
  int count = 0;
  for (TypeList *v = vars; v; v = v->next) {
    count++;
  }
  return count;
}

static TypeEnv *find_binding(TypeEnv *env, const char *name) {
  return lookup_type_ref(env, name);
}

static bool subst_maps_to(Subst *subst, int var_id, Type *expected) {
  Type *found = find_in_subst(subst, var_id);
  return found != NULL && types_equal(found, expected);
}

static bool typelist_matches_2(TypeList *list, Type *first, Type *second) {
  return list && list->type && types_equal(list->type, first) && list->next &&
         list->next->type && types_equal(list->next->type, second) &&
         list->next->next == NULL;
}

static bool has_constraint(TICtx *ctx, Type *left, Type *right) {
  for (Constraint *c = ctx->constraints; c != NULL; c = c->next) {
    if (c->kind != CONSTRAINT_EQUALITY) {
      continue;
    }
    if (types_equal(c->data.EQUALITY.left, left) &&
        types_equal(c->data.EQUALITY.right, right)) {
      return true;
    }
  }
  return false;
}

static bool predicate_is_trait(Predicate *pred, TypeClass *trait, Type *type,
                               Type *param0) {
  if (!pred || pred->kind != PRED_TRAIT || pred->trait != trait) {
    return false;
  }
  if (!types_equal(pred->data.TRAIT.type, type)) {
    return false;
  }
  if (!param0) {
    return pred->data.TRAIT.params == NULL;
  }
  return pred->data.TRAIT.params != NULL &&
         types_equal(pred->data.TRAIT.params->type, param0);
}

static bool has_trait_predicate(Predicate *preds, TypeClass *trait, Type *type,
                                Type *param0) {
  for (Predicate *p = preds; p; p = p->next) {
    if (predicate_is_trait(p, trait, type, param0)) {
      return true;
    }
  }
  return false;
}

static bool has_any_trait_predicate(Predicate *preds, TypeClass *trait) {
  for (Predicate *p = preds; p; p = p->next) {
    if (p->kind == PRED_TRAIT && p->trait == trait) {
      return true;
    }
  }
  return false;
}

static Type *make_module_type_from_env(TypeEnv *env, int size) {
  Type *mod = t_alloc(sizeof(Type));
  *mod = (Type){.kind = T_MODULE,
                .data = {.T_MODULE = {.env = env, .size = size}}};
  return mod;
}

static Ast *parse_and_infer(const char *input, TICtx *ctx) {
  reset_type_var_counter();
  Ast *ast = parse_input((char *)input, NULL);
  if (!ast) {
    return NULL;
  }
  memset(ctx, 0, sizeof(*ctx));
  ctx->err_stream = stderr;
  if (!infer(ast, ctx)) {
    return NULL;
  }
  return ast;
}

static void test_add_constraint_deduplicates_exact_equality() {
  start_test(__func__, __LINE__);
  TICtx ctx = {0};
  Type *var = next_tvar();

  add_constraint(&ctx, var, &t_int);
  add_constraint(&ctx, var, &t_int);

  assert_true(count_constraints(&ctx) == 1,
              "add_constraint deduplicates exact equality",
              "expected one deduplicated constraint, got %d",
              count_constraints(&ctx));
}

static void test_solve_constraints_function_unification() {
  start_test(__func__, __LINE__);
  TICtx ctx = {0};
  Type *a = next_tvar();
  Type *b = next_tvar();
  Type *lhs = type_fn(a, &t_int);
  Type *rhs = type_fn(&t_string, b);

  add_constraint(&ctx, lhs, rhs);
  Subst *subst = solve_constraints(ctx.constraints);

  assert_true(subst != NULL, "solve_constraints unifies function equality",
              "expected function unification to solve");
  if (!subst) {
    return;
  }

  assert_true(types_equal(apply_substitution(subst, a), &t_string),
              "function unification resolves argument variable",
              "expected argument variable to resolve to String");
  assert_true(types_equal(apply_substitution(subst, b), &t_int),
              "function unification resolves return variable",
              "expected return variable to resolve to Int");
}

static void test_solve_constraints_occurs_check_rejects() {
  start_test(__func__, __LINE__);
  TICtx ctx = {0};
  Type *a = next_tvar();
  Type *list_a = create_list_type_of_type(a);

  add_constraint(&ctx, a, list_a);
  Subst *subst = solve_constraints(ctx.constraints);

  assert_true(subst == NULL, "solve_constraints rejects occurs check cycle",
              "expected occurs check to reject an infinite type");
}

static void test_apply_substitution_rewrites_nested_function_types() {
  start_test(__func__, __LINE__);
  TICtx ctx = {0};
  Type *a = next_tvar();
  Type *fn = type_fn(a, create_list_type_of_type(a));

  add_constraint(&ctx, a, &t_int);
  Subst *subst = solve_constraints(ctx.constraints);

  assert_true(subst != NULL, "nested substitution exists",
              "expected substitution to exist");
  if (!subst) {
    return;
  }

  Type *applied = apply_substitution(subst, fn);
  bool ok =
      applied && applied->kind == T_FN &&
      types_equal(applied->data.T_FN.from, &t_int) &&
      types_equal(applied->data.T_FN.to, create_list_type_of_type(&t_int));
  assert_true(ok, "apply_substitution rewrites nested function type",
              "expected nested function type to be rewritten");
}

static void test_subst_table_tracks_populated_ids_without_duplicates() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();

  Subst *subst = subst_table_create(0);
  subst = subst_table_extend(subst, a->data.T_VAR.id, &t_int);
  subst = subst_table_extend(subst, b->data.T_VAR.id, &t_string);
  subst = subst_table_extend(subst, a->data.T_VAR.id, &t_num);

  bool count_ok = subst_table_binding_count(subst) == 2;
  bool ids_ok = subst_table_bound_var_id(subst, 0) == a->data.T_VAR.id &&
                subst_table_bound_var_id(subst, 1) == b->data.T_VAR.id;
  bool overwrite_ok = types_equal(subst_table_lookup(subst, a->data.T_VAR.id),
                                  &t_num);

  assert_true(count_ok,
              "subst_table tracks unique populated ids on overwrite",
              "expected two unique populated ids, got %d",
              subst_table_binding_count(subst));
  assert_true(ids_ok, "subst_table preserves populated id insertion order",
              "expected populated ids to preserve first-write order");
  assert_true(overwrite_ok, "subst_table overwrites existing binding in place",
              "expected overwritten binding to resolve to Num");
}

static void test_subst_table_empty_api_contract() {
  start_test(__func__, __LINE__);
  Subst *empty = subst_table_empty();

  bool empty_ok = subst_table_is_empty(empty);
  bool lookup_ok = subst_table_lookup(empty, 0) == NULL;
  bool count_ok = subst_table_binding_count(empty) == 0;
  bool id_ok = subst_table_bound_var_id(empty, 0) == -1;

  assert_true(empty_ok, "subst_table_empty reports empty sentinel correctly",
              "expected empty sentinel to be treated as empty");
  assert_true(lookup_ok, "subst_table_empty returns NULL on lookup miss",
              "expected lookup on empty sentinel to return NULL");
  assert_true(count_ok, "subst_table_empty reports zero populated bindings",
              "expected empty sentinel to report zero populated bindings");
  assert_true(id_ok, "subst_table_empty rejects populated-id access",
              "expected empty sentinel to reject populated-id access");
}

static void test_subst_table_lookup_miss_and_invalid_populated_index() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();

  Subst *subst = subst_table_create(0);
  subst = subst_table_extend(subst, a->data.T_VAR.id, &t_int);

  bool negative_lookup_ok = subst_table_lookup(subst, -1) == NULL;
  bool far_lookup_ok =
      subst_table_lookup(subst, a->data.T_VAR.id + 10) == NULL;
  bool negative_index_ok = subst_table_bound_var_id(subst, -1) == -1;
  bool high_index_ok = subst_table_bound_var_id(subst, 5) == -1;

  assert_true(negative_lookup_ok,
              "subst_table rejects negative lookup ids",
              "expected negative lookup id to return NULL");
  assert_true(far_lookup_ok, "subst_table returns NULL for unbound sparse id",
              "expected unbound sparse lookup to return NULL");
  assert_true(negative_index_ok,
              "subst_table rejects negative populated-id indices",
              "expected negative populated-id index to return -1");
  assert_true(high_index_ok,
              "subst_table rejects out-of-range populated-id indices",
              "expected out-of-range populated-id index to return -1");
}

static void test_subst_table_ensure_capacity_preserves_existing_bindings() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();
  Type *c = next_tvar();

  Subst *subst = subst_table_create(1);
  subst = subst_table_extend(subst, a->data.T_VAR.id, &t_int);
  subst = subst_table_extend(subst, c->data.T_VAR.id, &t_string);

  bool grown_ok = subst->cap > c->data.T_VAR.id;
  bool a_ok = types_equal(subst_table_lookup(subst, a->data.T_VAR.id), &t_int);
  bool c_ok =
      types_equal(subst_table_lookup(subst, c->data.T_VAR.id), &t_string);
  bool b_ok = subst_table_lookup(subst, b->data.T_VAR.id) == NULL;
  bool count_ok = subst_table_binding_count(subst) == 2;

  assert_true(grown_ok, "subst_table grows capacity for higher sparse ids",
              "expected table capacity to grow beyond highest inserted id");
  assert_true(a_ok, "subst_table growth preserves lower existing bindings",
              "expected lower binding to survive capacity growth");
  assert_true(c_ok, "subst_table growth preserves new higher binding",
              "expected higher binding to be stored after growth");
  assert_true(b_ok, "subst_table growth leaves intermediate ids unbound",
              "expected skipped intermediate id to remain unbound");
  assert_true(count_ok,
              "subst_table growth preserves unique populated binding count",
              "expected two populated bindings after sparse growth");
}

static void test_subst_table_clone_preserves_populated_ids_and_bindings() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();

  Subst *subst = subst_table_create(0);
  subst = subst_table_extend(subst, a->data.T_VAR.id, &t_int);
  subst = subst_table_extend(subst, b->data.T_VAR.id, &t_string);

  Subst *copy = subst_table_clone(subst);

  bool count_ok = copy && subst_table_binding_count(copy) == 2;
  bool ids_ok = copy && subst_table_bound_var_id(copy, 0) == a->data.T_VAR.id &&
                subst_table_bound_var_id(copy, 1) == b->data.T_VAR.id;
  bool bindings_ok = copy &&
                     types_equal(subst_table_lookup(copy, a->data.T_VAR.id),
                                 &t_int) &&
                     types_equal(subst_table_lookup(copy, b->data.T_VAR.id),
                                 &t_string);

  assert_true(count_ok, "subst_table_clone preserves populated binding count",
              "expected clone to preserve populated binding count");
  assert_true(ids_ok, "subst_table_clone preserves populated id list",
              "expected clone to preserve populated id order");
  assert_true(bindings_ok, "subst_table_clone preserves bound values",
              "expected clone to preserve bound values");
}

static void test_compose_subst_preserves_sparse_bindings_from_both_inputs() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();
  Type *c = next_tvar();

  Subst *s1 = subst_table_create(0);
  s1 = subst_table_extend(s1, a->data.T_VAR.id, b);

  Subst *s2 = subst_table_create(0);
  s2 = subst_table_extend(s2, b->data.T_VAR.id, &t_int);
  s2 = subst_table_extend(s2, c->data.T_VAR.id, &t_string);

  Subst *composed = compose_subst(s1, s2);

  bool count_ok = composed && subst_table_binding_count(composed) == 3;
  bool a_ok = composed && subst_maps_to(composed, a->data.T_VAR.id, &t_int);
  bool b_ok = composed && subst_maps_to(composed, b->data.T_VAR.id, &t_int);
  bool c_ok = composed && subst_maps_to(composed, c->data.T_VAR.id, &t_string);

  assert_true(count_ok, "compose_subst retains sparse bindings from both sides",
              "expected composed substitution to contain three live bindings");
  assert_true(a_ok, "compose_subst applies rhs bindings through lhs values",
              "expected composed substitution to map a to Int");
  assert_true(b_ok, "compose_subst preserves rhs binding for shared graph",
              "expected composed substitution to preserve b -> Int");
  assert_true(c_ok, "compose_subst preserves unrelated rhs sparse binding",
              "expected composed substitution to preserve c -> String");
}

static void test_freshen_map_rewrites_nested_type_structure() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();
  Type *fresh_a = next_tvar();
  Type *fresh_b = next_tvar();

  FreshenMap map = {0};
  freshen_map_extend(&map, a->data.T_VAR.id, fresh_a);
  freshen_map_extend(&map, b->data.T_VAR.id, fresh_b);

  Type *nested =
      type_fn(create_list_type_of_type(a), create_coroutine_instance_type(b));
  Type *freshened = freshen_map_apply_to_type(&map, nested);

  bool ok = freshened && freshened->kind == T_FN &&
            types_equal(freshened->data.T_FN.from,
                        create_list_type_of_type(fresh_a)) &&
            types_equal(freshened->data.T_FN.to,
                        create_coroutine_instance_type(fresh_b));

  assert_true(ok, "freshen_map rewrites nested fn/cons type structure",
              "expected freshen_map to rewrite nested type variables");
}

static void test_freshen_map_rewrites_typelist_and_overwrites_existing_entry() {
  start_test(__func__, __LINE__);
  reset_type_var_counter();
  Type *a = next_tvar();
  Type *b = next_tvar();
  Type *fresh_a = next_tvar();
  Type *fresh_b1 = next_tvar();
  Type *fresh_b2 = next_tvar();

  FreshenMap map = {0};
  freshen_map_extend(&map, a->data.T_VAR.id, fresh_a);
  freshen_map_extend(&map, b->data.T_VAR.id, fresh_b1);
  freshen_map_extend(&map, b->data.T_VAR.id, fresh_b2);

  TypeList params = {.type = a, .next = &(TypeList){.type = b, .next = NULL}};
  TypeList *freshened = freshen_map_apply_to_typelist(&map, &params);

  bool list_ok = typelist_matches_2(freshened, fresh_a, fresh_b2);
  bool lookup_ok =
      types_equal(freshen_map_lookup(&map, b->data.T_VAR.id), fresh_b2);

  assert_true(list_ok, "freshen_map rewrites typelist using latest mappings",
              "expected typelist freshening to apply rewritten vars");
  assert_true(lookup_ok, "freshen_map_extend overwrites existing source id",
              "expected freshen_map lookup to return latest overwritten type");
}

static void test_import_binds_module_value_into_scope() {
  start_test(__func__, __LINE__);
  TypeEnv member = {.name = "answer", .type = &t_int};
  Type *module_type = make_module_type_from_env(&member, 1);
  TypeEnv existing = {.name = "Existing", .type = module_type};
  TICtx ctx = {.env = &existing, .err_stream = stderr};
  Ast import_ast = {.tag = AST_IMPORT,
                    .data = {.AST_IMPORT = {.identifier = "Existing",
                                            .fully_qualified_name = NULL,
                                            .import_all = false}}};

  Type *result = infer_expr(&import_ast, &ctx);
  TypeEnv *bound = lookup_type_ref(ctx.env, "Existing");

  assert_true(result == module_type,
              "import returns existing module type from scope",
              "expected import of scoped module to return its module type");
  assert_true(bound != NULL && bound->type == module_type,
              "import binds module value into current scope",
              "expected import to bind module value in current scope");
}

static void test_open_injects_module_env_entries_into_scope() {
  start_test(__func__, __LINE__);
  Type *a = tvar("a");
  Type *id_type = type_fn(a, a);
  TypeList scheme_vars = {.type = a, .next = NULL};
  Predicate *preds = predicate_append(NULL, GenericArithmetic, a);
  TypeEnv id_entry = {.name = "id",
                      .type = id_type,
                      .scheme_vars = &scheme_vars,
                      .predicates = preds,
                      .is_opened_var = false,
                      .next = NULL};
  Type *module_type = make_module_type_from_env(&id_entry, 1);
  TypeEnv module_binding = {.name = "M", .type = module_type};
  TICtx ctx = {.env = &module_binding, .err_stream = stderr};
  Ast open_ast = {.tag = AST_IMPORT,
                  .data = {.AST_IMPORT = {.identifier = "M",
                                          .fully_qualified_name = NULL,
                                          .import_all = true}}};

  Type *result = infer_expr(&open_ast, &ctx);
  TypeEnv *opened = lookup_type_ref(ctx.env, "id");

  bool opened_ok = opened && opened->is_opened_var &&
                   opened->scheme_vars == &scheme_vars &&
                   opened->predicates == preds &&
                   opened->type == id_type;

  assert_true(result == module_type, "open returns module type",
              "expected open to return the opened module type");
  assert_true(opened_ok, "open injects module env entry with metadata intact",
              "expected open to inject module env entry into scope");
}

static void test_extract_member_from_sum_type_finds_constructor_by_name() {
  start_test(__func__, __LINE__);
  Type *some = &TCONS(TYPE_NAME_SOME, 1, &t_int);
  Type *none = &TCONS(TYPE_NAME_NONE, 0);
  Type *opt = &TSUM(2, TYPE_NAME_OPTION, some, none);
  Ast ctor = {.tag = AST_IDENTIFIER,
              .data = {.AST_IDENTIFIER = {.value = TYPE_NAME_SOME,
                                          .length = (int)strlen(TYPE_NAME_SOME)}}};

  Type *member = extract_member_from_sum_type(opt, &ctor);

  assert_true(member == some,
              "extract_member_from_sum_type finds constructor in T_SUM",
              "expected Some constructor to be found in Option sum type");
}

static void test_extract_member_from_sum_type_idx_handles_record_access_name() {
  start_test(__func__, __LINE__);
  Type *left = &TCONS("Left", 1, &t_int);
  Type *right = &TCONS("Right", 1, &t_string);
  Type *either = &TSUM(2, "Either", left, right);
  Ast member = {.tag = AST_IDENTIFIER,
                .data = {.AST_IDENTIFIER = {.value = "Right", .length = 5}}};
  Ast record = {.tag = AST_IDENTIFIER,
                .data = {.AST_IDENTIFIER = {.value = "Either", .length = 6}}};
  Ast access = {.tag = AST_RECORD_ACCESS,
                .data = {.AST_RECORD_ACCESS = {.record = &record,
                                               .member = &member}}};
  int idx = -1;

  Type *found = extract_member_from_sum_type_idx(either, &access, &idx);

  assert_true(found == right,
              "extract_member_from_sum_type_idx resolves constructor via access tail",
              "expected Right constructor to be resolved from record access");
  assert_true(idx == 1, "extract_member_from_sum_type_idx reports constructor index",
              "expected Right constructor index to be 1, got %d", idx);
}

static void test_instantiate_env_freshens_scheme_vars_and_predicates() {
  start_test(__func__, __LINE__);
  Type *a = tvar("a");
  Type *fn_type = type_fn(a, a);
  TypeList scheme_vars = {.type = a, .next = NULL};
  Predicate *preds = predicate_append(NULL, GenericArithmetic, a);
  TypeEnv entry = {.name = "id",
                   .type = fn_type,
                   .scheme_vars = &scheme_vars,
                   .predicates = preds};

  TICtx ctx1 = {0};
  TICtx ctx2 = {0};
  Type *inst1 = instantiate_env(&entry, &ctx1);
  Type *inst2 = instantiate_env(&entry, &ctx2);

  bool same_within_inst1 =
      inst1 && inst1->kind == T_FN &&
      types_equal(inst1->data.T_FN.from, inst1->data.T_FN.to);
  bool same_within_inst2 =
      inst2 && inst2->kind == T_FN &&
      types_equal(inst2->data.T_FN.from, inst2->data.T_FN.to);
  bool fresh_between_instantiations =
      same_within_inst1 && same_within_inst2 &&
      !types_equal(inst1->data.T_FN.from, inst2->data.T_FN.from);
  bool predicate_freshened =
      ctx1.predicates && ctx1.predicates->kind == PRED_TRAIT &&
      ctx1.predicates->trait == GenericArithmetic &&
      types_equal(ctx1.predicates->data.TRAIT.type, inst1->data.T_FN.from);

  assert_true(fresh_between_instantiations,
              "instantiate_env freshens scheme vars per call",
              "expected fresh scheme vars on each instantiation");
  assert_true(predicate_freshened,
              "instantiate_env freshens attached predicates",
              "expected attached predicates to be freshened with the type");
}

static void test_resolve_predicates_from_succeeds_for_double_from_int() {
  start_test(__func__, __LINE__);
  TypeList params = {.type = &t_int, .next = NULL};
  Predicate *preds =
      predicate_append_applied(NULL, GenericFrom, &t_num, &params);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);
  assert_true(rc == 0, "resolve_predicates accepts Double : From<Int>",
              "expected Double : From<Int> obligation to resolve");
}

static void test_resolve_predicates_from_succeeds_for_double_from_bool() {
  start_test(__func__, __LINE__);
  TypeList params = {.type = &t_bool, .next = NULL};
  Predicate *preds =
      predicate_append_applied(NULL, GenericFrom, &t_num, &params);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);
  assert_true(rc == 0, "resolve_predicates accepts Double : From<Bool>",
              "expected Double : From<Bool> obligation to resolve");
}

static void test_resolve_predicates_from_fails_for_int_from_double() {
  start_test(__func__, __LINE__);
  TypeList params = {.type = &t_num, .next = NULL};
  Predicate *preds =
      predicate_append_applied(NULL, GenericFrom, &t_int, &params);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);
  assert_true(rc != 0, "resolve_predicates rejects Int : From<Double>",
              "expected Int : From<Double> obligation to fail");
}

static void test_resolve_predicates_from_succeeds_for_coroutine_from_list() {
  start_test(__func__, __LINE__);
  Type *cor = create_coroutine_instance_type(&t_int);
  Type *list = create_list_type_of_type(&t_int);
  TypeList params = {.type = list, .next = NULL};
  Predicate *preds = predicate_append_applied(NULL, GenericFrom, cor, &params);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);
  assert_true(
      rc == 0, "resolve_predicates accepts Coroutine<Int> : From<List<Int>>",
      "expected Coroutine<Int> : From<List<Int>> obligation to resolve");
}

static void test_resolve_predicates_from_succeeds_for_coroutine_from_array() {
  start_test(__func__, __LINE__);
  Type *cor = create_coroutine_instance_type(&t_int);
  Type *array = create_array_type(&t_int);
  TypeList params = {.type = array, .next = NULL};
  Predicate *preds = predicate_append_applied(NULL, GenericFrom, cor, &params);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);
  assert_true(
      rc == 0, "resolve_predicates accepts Coroutine<Int> : From<Array<Int>>",
      "expected Coroutine<Int> : From<Array<Int>> obligation to resolve");
}

static void
test_infer_application_emits_from_predicate_for_concrete_conversion() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let f = fn x: (Double) -> x;;\n"
                             "f 1;\n",
                             &ctx);

  assert_true(ast != NULL, "conversion application infers successfully",
              "expected program to infer successfully");
  if (!ast) {
    return;
  }

  assert_true(
      !has_constraint(&ctx, &t_int, &t_num) &&
          !has_constraint(&ctx, &t_num, &t_int),
      "conversion application avoids direct Int ~ Double equality",
      "expected application hook to avoid direct Int ~ Double equality");
}

static void test_infer_application_converts_list_to_coroutine_parameter() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Type *expected = create_coroutine_instance_type(&t_int);
  Ast *ast = parse_and_infer("cor_loop [1, 2, 3]\n", &ctx);

  assert_true(ast != NULL, "list argument converts to coroutine parameter",
              "expected List<Int> to adapt to Coroutine<Int> via From");
  if (!ast) {
    return;
  }

  assert_true(types_equal(ast->type, expected),
              "list-to-coroutine application returns Coroutine<Int>",
              "expected application result type to be Coroutine<Int>");
}

static void test_infer_application_converts_array_to_coroutine_parameter() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Type *expected = create_coroutine_instance_type(&t_int);
  Ast *ast = parse_and_infer("cor_loop [|1, 2, 3|]\n", &ctx);

  assert_true(ast != NULL, "array argument converts to coroutine parameter",
              "expected Array<Int> to adapt to Coroutine<Int> via From");
  if (!ast) {
    return;
  }

  assert_true(types_equal(ast->type, expected),
              "array-to-coroutine application returns Coroutine<Int>",
              "expected application result type to be Coroutine<Int>");
}

static void test_infer_application_uses_equality_for_generic_parameter() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let id = fn x -> x;;\n"
                             "id 1;\n",
                             &ctx);

  assert_true(ast != NULL, "generic application infers successfully",
              "expected generic application to infer");
  if (!ast) {
    return;
  }

  assert_true(types_equal(ast->type, &t_int), "generic application returns Int",
              "expected id 1 to infer Int");
  assert_true(!has_trait_predicate(ctx.predicates, GenericFrom, &t_num, &t_int),
              "generic application emits no From predicate",
              "expected no From predicate for direct generic match");
}

static void test_infer_application_direct_concrete_match_emits_no_from() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let f = fn x: (Int) -> x;;\n"
                             "f 1;\n",
                             &ctx);

  assert_true(ast != NULL, "concrete application infers successfully",
              "expected concrete application to infer successfully");
  if (!ast) {
    return;
  }

  assert_true(types_equal(ast->type, &t_int),
              "concrete application returns Int",
              "expected concrete application result type to be Int");
  assert_true(!has_any_trait_predicate(ctx.predicates, GenericFrom),
              "concrete application emits no From predicate",
              "expected no From predicate for exact concrete application");
}

static void test_let_generalizes_lambda_binding() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let id = fn x -> x;;\n", &ctx);
  TypeEnv *entry = find_binding(ctx.env, "id");

  assert_true(ast != NULL, "let-bound lambda infers successfully",
              "expected let-bound lambda to infer");
  assert_true(entry != NULL && entry->type && entry->type->kind == T_FN,
              "let-bound lambda creates function binding",
              "expected id binding to exist with a function type");
  assert_true(entry != NULL && count_scheme_vars(entry->scheme_vars) >= 1,
              "let-bound lambda binding is generalized",
              "expected id binding to be generalized");
}

static void test_generalize_env_respects_outer_free_vars() {
  start_test(__func__, __LINE__);
  Type *outer_var = tvar("outer");
  Type *local_var = tvar("local");
  TypeEnv outer = {.name = "x", .type = outer_var};
  TypeEnv entry = {.name = "f", .type = type_fn(outer_var, local_var)};

  generalize_env(&entry, &outer);

  bool one_scheme_var = count_scheme_vars(entry.scheme_vars) == 1;
  bool generalized_local_only =
      one_scheme_var && entry.scheme_vars->type &&
      entry.scheme_vars->type->kind == T_VAR &&
      strcmp(entry.scheme_vars->type->data.T_VAR.name, "local") == 0;

  assert_true(generalized_local_only, "generalize_env excludes outer free vars",
              "expected only vars not free in the outer env to generalize");
}

static void test_match_expression_unifies_branch_results() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let f = fn l ->\n"
                             "  match l with\n"
                             "    | x::_ -> x\n"
                             "    | [] -> 0\n"
                             ";;\n",
                             &ctx);

  Type expected = MAKE_FN_TYPE_2(&TLIST(&t_int), &t_int);
  assert_true(ast != NULL, "match expression infers successfully",
              "expected match expression to infer");
  if (!ast) {
    return;
  }

  assert_true(types_equal(ast->type, &expected),
              "match expression unifies branch result types",
              "expected branch result unification to produce List<Int> -> Int");
}

static void test_resolve_predicates_leaves_generic_trait_deferred() {
  start_test(__func__, __LINE__);
  Type *a = tvar("a");
  Predicate *preds = predicate_append(NULL, GenericArithmetic, a);
  Subst *subst = NULL;

  int rc = resolve_predicates(&subst, preds);

  assert_true(rc == 0, "generic trait obligation remains deferred",
              "expected generic trait obligation to remain deferred");
  assert_true(
      subst == NULL, "generic deferred obligation leaves subst unchanged",
      "expected deferred generic trait obligation to avoid extending subst");
}

static void test_polymorphic_let_binding_instantiates_at_multiple_types() {
  start_test(__func__, __LINE__);
  TICtx ctx;
  Ast *ast = parse_and_infer("let id = fn x -> x;;\n"
                             "(id 1, id \"hello\")\n",
                             &ctx);
  Type expected = TTUPLE(2, &t_int, &t_string);

  assert_true(ast != NULL, "polymorphic let binding infers successfully",
              "expected polymorphic binding to infer across multiple uses");
  if (!ast) {
    return;
  }

  assert_true(
      types_equal(ast->type, &expected),
      "polymorphic let binding instantiates at Int and String",
      "expected polymorphic let-binding to instantiate at Int and String");
}

static void test_infer_final_rewrites_nested_ast_annotations() {
  start_test(__func__, __LINE__);
  Type *a = tvar("a");
  Ast ident = {.tag = AST_IDENTIFIER,
               .type = a,
               .data = {.AST_IDENTIFIER = {.value = "x", .length = 1}}};
  Ast app = {.tag = AST_APPLICATION,
             .type = a,
             .data = {.AST_APPLICATION = {
                          .function = &ident,
                          .args = NULL,
                          .len = 0,
                      }}};
  int cap = a->data.T_VAR.id + 1;
  Type **bindings = t_alloc(sizeof(Type *) * (size_t)cap);
  unsigned char *occupied = t_alloc(sizeof(unsigned char) * (size_t)cap);
  int *present_ids = t_alloc(sizeof(int));
  memset(bindings, 0, sizeof(Type *) * (size_t)cap);
  memset(occupied, 0, sizeof(unsigned char) * (size_t)cap);
  bindings[a->data.T_VAR.id] = &t_int;
  occupied[a->data.T_VAR.id] = 1;
  present_ids[0] = a->data.T_VAR.id;
  Subst subst = {.bindings = bindings,
                 .occupied = occupied,
                 .present_ids = present_ids,
                 .cap = cap,
                 .count = 1,
                 .present_cap = 1};
  Solution solved = {.subst = &subst};
  TICtx ctx = {0};

  infer_final(&app, &solved, &ctx);

  assert_true(types_equal(app.type, &t_int),
              "infer_final rewrites root annotation",
              "expected root AST annotation to be rewritten");
  assert_true(types_equal(ident.type, &t_int),
              "infer_final rewrites nested annotation",
              "expected nested AST annotation to be rewritten");
}

static void test_infer_solve_succeeds_with_empty_constraints() {
  start_test(__func__, __LINE__);
  TICtx ctx = {0};
  Solution sol = {0};

  int rc = infer_solve(&ctx, &sol);
  assert_true(rc == 0 && sol.subst == NULL,
              "infer_solve succeeds on empty constraints",
              "expected infer_solve to succeed on an empty constraint set");
}

static void test_module_subst_isolation(void) {
  start_test(__func__, __LINE__);
  Type *var = next_tvar();
  TypeList scheme = {.type = var};
  Predicate *pred = predicate_append_has_field(NULL, var, "value", var);
  TypeEnv member = {.name = "value", .type = var,
                    .scheme_vars = &scheme, .predicates = pred};
  Type inner = {.kind = T_MODULE,
                .data.T_MODULE = {.env = &member, .size = 1}};
  TypeEnv nested = {.name = "Inner", .type = &inner};
  Type module = {.kind = T_MODULE,
                 .data.T_MODULE = {.env = &nested, .size = 1}};
  Subst *ints = subst_table_extend(NULL, var->data.T_VAR.id, &t_int);
  Subst *nums = subst_table_extend(NULL, var->data.T_VAR.id, &t_num);

  // Two callers must not specialize the shared module's types or predicates.
  Type *first = apply_subst_to_type(ints, &module);
  Type *second = apply_subst_to_type(nums, &module);
  TypeEnv *a = first->data.T_MODULE.env->type->data.T_MODULE.env;
  TypeEnv *b = second->data.T_MODULE.env->type->data.T_MODULE.env;
  assert_true(member.type == var && member.predicates == pred &&
                  pred->data.HAS_FIELD.record == var &&
                  member.scheme_vars == &scheme && scheme.type == var &&
                  nested.type == &inner,
              "module substitution preserves definitions",
              "shared types, schemes or predicates changed");
  assert_true(a->type == &t_int && b->type == &t_num &&
                  a->predicates->data.HAS_FIELD.record == &t_int &&
                  b->predicates->data.HAS_FIELD.record == &t_num,
              "module substitutions remain independent",
              "a caller inherited another caller's substitution");
}

int main(void) {
  reset_type_var_counter();
  initialize_builtin_types();
  test_module_subst_isolation();

  test_add_constraint_deduplicates_exact_equality();
  test_solve_constraints_function_unification();
  test_solve_constraints_occurs_check_rejects();
  test_apply_substitution_rewrites_nested_function_types();
  test_subst_table_empty_api_contract();
  test_subst_table_tracks_populated_ids_without_duplicates();
  test_subst_table_lookup_miss_and_invalid_populated_index();
  test_subst_table_ensure_capacity_preserves_existing_bindings();
  test_subst_table_clone_preserves_populated_ids_and_bindings();
  test_compose_subst_preserves_sparse_bindings_from_both_inputs();
  test_freshen_map_rewrites_nested_type_structure();
  test_freshen_map_rewrites_typelist_and_overwrites_existing_entry();
  test_import_binds_module_value_into_scope();
  test_open_injects_module_env_entries_into_scope();
  test_extract_member_from_sum_type_finds_constructor_by_name();
  test_extract_member_from_sum_type_idx_handles_record_access_name();
  test_instantiate_env_freshens_scheme_vars_and_predicates();
  test_resolve_predicates_from_succeeds_for_double_from_int();
  test_resolve_predicates_from_succeeds_for_double_from_bool();
  test_resolve_predicates_from_fails_for_int_from_double();
  test_resolve_predicates_from_succeeds_for_coroutine_from_list();
  test_resolve_predicates_from_succeeds_for_coroutine_from_array();
  test_infer_application_emits_from_predicate_for_concrete_conversion();
  test_infer_application_converts_list_to_coroutine_parameter();
  test_infer_application_converts_array_to_coroutine_parameter();
  test_infer_application_uses_equality_for_generic_parameter();
  test_infer_application_direct_concrete_match_emits_no_from();
  test_let_generalizes_lambda_binding();
  test_generalize_env_respects_outer_free_vars();
  test_match_expression_unifies_branch_results();
  test_resolve_predicates_leaves_generic_trait_deferred();
  test_polymorphic_let_binding_instantiates_at_multiple_types();
  test_infer_final_rewrites_nested_ast_annotations();
  test_infer_solve_succeeds_with_empty_constraints();

  fprintf(stderr, "\nResults: %d passed, %d failed\n", tests_passed,
          tests_failed);
  return tests_failed == 0 ? 0 : 1;
}
