// #include "parse.h"
#include "config.h"
#include "input.h"
#include "lex.yy.h"
#include "modules.h"
#include "serde.h"
#include "y.tab.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

ParsingContext pctx = {.custom_binops = NULL};
static parse_error_info last_parse_error = {0};

const char *__base_dir = NULL;
void set_base_dir(const char *dir) { __base_dir = dir; }

void parse_clear_error(void) {
  memset(&last_parse_error, 0, sizeof(last_parse_error));
}

void parse_record_error(const char *message, int line, int col,
                        long long absolute_offset, const char *near_text,
                        const char *filename) {
  if (last_parse_error.has_error) {
    return;
  }

  last_parse_error.has_error = true;
  last_parse_error.line = line > 0 ? line : 1;
  last_parse_error.col = col > 0 ? col : 1;
  last_parse_error.absolute_offset = absolute_offset >= 0 ? absolute_offset : 0;
  last_parse_error.filename = filename;
  snprintf(last_parse_error.message, sizeof(last_parse_error.message), "%s",
           message ? message : "syntax error");
  snprintf(last_parse_error.near_text, sizeof(last_parse_error.near_text), "%s",
           near_text ? near_text : "");
}

const parse_error_info *parse_last_error(void) { return &last_parse_error; }

static void *__palloc(size_t size) {
  void *mem = malloc(size);
  memset(mem, 0, size);
  return mem;
}
static void *__prealloc(void *p, size_t size) { return realloc(p, size); }

AllocatorFnType palloc = __palloc;
ReAllocatorFnType prealloc = __prealloc;
custom_binops_t *__custom_binops = NULL;

typedef struct {
  const char *src;
  size_t *starts;
  size_t count;
} LineIndex;

static LineIndex lines;

// Each parse owns its index, even when an editor reuses the input buffer.
static int parse_indexed(const char *src) {
  LineIndex saved = lines;
  size_t count = 1;
  for (const char *p = src; *p; p++) {
    count += *p == '\n';
  }
  size_t *starts = calloc(count + 1, sizeof(*starts));
  if (starts) {
    size_t i = 1;
    const char *p = src;
    for (; *p; p++) {
      if (*p == '\n') {
        starts[i++] = p - src + 1;
      }
    }
    // Include the end-of-input position in the final line.
    starts[count] = p - src + 1;
  }
  lines = (LineIndex){src, starts, count};
  int status = yyparse();
  lines = saved;
  free(starts);
  return status;
}

static long long offset_for_line_col(const char *src, int target_line,
                                     int target_col) {
  if (lines.starts && src == lines.src) {
    size_t end = lines.starts[lines.count] - 1;
    if (target_line < 1 || (size_t)target_line > lines.count || target_col < 1) {
      return end;
    }
    size_t pos = lines.starts[target_line - 1] + (size_t)(target_col - 1);
    return pos < lines.starts[target_line] ? pos : end;
  }

  long long offset = 0;
  int line = 1;
  int col = 1;

  if (!src) {
    return 0;
  }

  while (src[offset] != '\0') {
    if (line == target_line && col == target_col) {
      return offset;
    }

    if (src[offset] == '\n') {
      line++;
      col = 1;
    } else {
      col++;
    }
    offset++;
  }

  return offset;
}

static void ast_copy_loc(Ast *dst, Ast *src) {
  loc_info *src_loc;

  if (!dst || !dst->loc_info || !src || !src->loc_info) {
    return;
  }

  src_loc = src->loc_info;
  dst->loc_info->line = src_loc->line;
  dst->loc_info->col = src_loc->col;
  dst->loc_info->col_end = src_loc->col_end;
  dst->loc_info->src_file = src_loc->src_file;
  dst->loc_info->src_content = src_loc->src_content;
  dst->loc_info->src_ptr = src_loc->src_ptr;
  dst->loc_info->absolute_offset = src_loc->absolute_offset;
}

void add_custom_binop(const char *binop_name) {
  if (!binop_name || binop_name[0] == '\0') {
    return;
  }
  // printf("add custom binop '%s'\n", binop_name);
  custom_binops_t *new_custom_binops = palloc(sizeof(custom_binops_t));
  new_custom_binops->binop = binop_name;
  new_custom_binops->next = pctx.custom_binops;
  pctx.custom_binops = new_custom_binops;
}

Ast *Ast_new(enum ast_tag tag) {
  Ast *node = palloc(sizeof(Ast));
  loc_info *loc = palloc(sizeof(loc_info));
  loc->line = yylloc.last_line;
  loc->col = yylloc.first_column;
  loc->col_end = yylloc.last_column;
  loc->src_file = pctx.cur_script;
  loc->src_content = pctx.cur_script_content;
  loc->src_ptr = pctx.cur_script_content + yyprevoffset;
  loc->absolute_offset = yyprevoffset;
  loc->paren_start = 0;
  loc->paren_end = 0;
  node->tag = tag;
  node->loc_info = loc;
  return node;
}

void ast_set_loc(Ast *node, int first_line, int first_col, int last_line,
                 int last_col) {
  long long offset;

  if (!node || !node->loc_info) {
    return;
  }

  offset = offset_for_line_col(pctx.cur_script_content, first_line, first_col);
  node->loc_info->line = first_line;
  node->loc_info->col = first_col;
  node->loc_info->col_end = last_col;
  node->loc_info->src_file = pctx.cur_script;
  node->loc_info->src_content = pctx.cur_script_content;
  node->loc_info->src_ptr = pctx.cur_script_content + offset;
  node->loc_info->absolute_offset = offset;
  (void)last_line;
}

void ast_set_parens(Ast *node, int first_line, int first_col, int last_line,
                    int last_col) {
  if (!node || !node->loc_info) {
    return;
  }

  // Keep group boundaries separate from identifier and expression locations.
  node->loc_info->paren_start =
      offset_for_line_col(pctx.cur_script_content, first_line, first_col);
  node->loc_info->paren_end =
      offset_for_line_col(pctx.cur_script_content, last_line, last_col) + 1;

  // Bodies are flattened later; keep the enclosing group on each statement.
  if (node->tag == AST_BODY) {
    for (AstList *stmt = node->data.AST_BODY.stmts; stmt; stmt = stmt->next) {
      stmt->ast->loc_info->paren_start = node->loc_info->paren_start;
      stmt->ast->loc_info->paren_end = node->loc_info->paren_end;
    }
  }
}

void ast_body_push(Ast *body, Ast *stmt) {
  if (!stmt) {
    return;
  }
  if (stmt->tag != AST_BODY) {
    AstList *new_node = palloc(sizeof(AstList));
    new_node->ast = stmt;
    new_node->next = NULL;

    if (body->data.AST_BODY.stmts == NULL) {
      ast_copy_loc(body, stmt);
      body->data.AST_BODY.stmts = new_node;
      body->data.AST_BODY.tail = new_node;
    } else {
      body->data.AST_BODY.tail->next = new_node;
      body->data.AST_BODY.tail = new_node;
    }
    body->data.AST_BODY.len++;
    return;
  }
  if (stmt->tag == AST_BODY) {
    AstList *current = stmt->data.AST_BODY.stmts;
    while (current != NULL) {
      ast_body_push(body, current->ast);
      current = current->next;
    }
    return;
  }
}

Ast *ast_binop(token_type op, Ast *left, Ast *right) {
  if (op == TOKEN_RANGE_TO) {
    Ast *range = Ast_new(AST_RANGE_EXPRESSION);
    range->data.AST_RANGE_EXPRESSION.from = left;
    range->data.AST_RANGE_EXPRESSION.to = right;
    ast_copy_loc(range, left);
    return range;
  }
  Ast *node = Ast_new(AST_APPLICATION);

  Ast *function;
  switch (op) {
  case TOKEN_ASSIGNMENT: {

    if (left->tag == AST_APPLICATION &&
        left->data.AST_APPLICATION.function->tag == AST_IDENTIFIER &&
        left->data.AST_APPLICATION.len == 2 &&
        strcmp(left->data.AST_APPLICATION.function->data.AST_IDENTIFIER.value,
               "array_at") == 0) {

      Ast *app = ast_application(ast_identifier((ObjString){"array_set", 9}),
                                 left->data.AST_APPLICATION.args);

      app = ast_application(app, left->data.AST_APPLICATION.args + 1);
      app = ast_application(app, right);
      // printf("assignment\n");
      // print_ast(app);
      return app;
    }

    function = ast_identifier((ObjString){DYNAMIC_SET, sizeof(DYNAMIC_SET) - 1});
    break;
  }
  case TOKEN_PLUS: {
    function = ast_identifier((ObjString){"+", 1});
    break;
  }

  case TOKEN_MINUS: {
    function = ast_identifier((ObjString){"-", 1});
    break;
  }

  case TOKEN_STAR: {
    function = ast_identifier((ObjString){"*", 1});
    break;
  }

  case TOKEN_SLASH: {
    function = ast_identifier((ObjString){"/", 1});
    break;
  }

  case TOKEN_MODULO: {
    function = ast_identifier((ObjString){"%", 1});
    break;
  }

  case TOKEN_LT: {
    function = ast_identifier((ObjString){"<", 1});
    break;
  }

  case TOKEN_GT: {
    function = ast_identifier((ObjString){">", 1});
    break;
  }

  case TOKEN_LTE: {
    function = ast_identifier((ObjString){"<=", 2});
    break;
  }

  case TOKEN_GTE: {
    function = ast_identifier((ObjString){">=", 2});
    break;
  }

  case TOKEN_EQUALITY: {
    function = ast_identifier((ObjString){"==", 2});
    break;
  }

  case TOKEN_NOT_EQUAL: {
    function = ast_identifier((ObjString){"!=", 2});
    break;
  }

  case TOKEN_DOUBLE_COLON: {
    function = ast_identifier((ObjString){"::", 2});
    break;
  }

  case TOKEN_DOUBLE_AMP: {
    function = ast_identifier((ObjString){"&&", 2});
    break;
  }

  case TOKEN_DOUBLE_PIPE: {
    function = ast_identifier((ObjString){"||", 2});
    break;
  }
  }

  node->data.AST_APPLICATION.function = function;
  node->data.AST_APPLICATION.args = malloc(sizeof(Ast) * 2);
  node->data.AST_APPLICATION.args[0] = *left;
  node->data.AST_APPLICATION.args[1] = *right;
  node->data.AST_APPLICATION.len = 2;
  ast_copy_loc(node, left);
  return node;
}

Ast *ast_unop(token_type op, Ast *right) {
  switch (op) {
  case TOKEN_STAR: {
    Ast *node = Ast_new(AST_APPLICATION);
    node->data.AST_APPLICATION.function =
        ast_identifier((ObjString){"deref", 5});
    node->data.AST_APPLICATION.args = malloc(sizeof(Ast));
    node->data.AST_APPLICATION.args[0] = *right;
    node->data.AST_APPLICATION.len = 1;
    ast_copy_loc(node, right);
    return node;
  }
  case TOKEN_AMPERSAND: {
    Ast *node = Ast_new(AST_APPLICATION);
    node->data.AST_APPLICATION.function =
        ast_identifier((ObjString){"addrof", 6});
    node->data.AST_APPLICATION.args = malloc(sizeof(Ast) * 1);
    node->data.AST_APPLICATION.args[0] = *right;
    node->data.AST_APPLICATION.len = 1;
    ast_copy_loc(node, right);
    return node;
  }
  default: {
    Ast *node = Ast_new(AST_UNOP);
    node->data.AST_BINOP.op = op;
    node->data.AST_BINOP.right = right;
    ast_copy_loc(node, right);
    return node;
  }
  }
}

Ast *ast_identifier(ObjString id) {
  const char *name = id.chars;
  int length = id.length;
  Ast *node = Ast_new(AST_IDENTIFIER);
  node->data.AST_IDENTIFIER.value = name;
  node->data.AST_IDENTIFIER.length = length;
  return node;
}

Ast *ast_let(Ast *name, Ast *expr, Ast *in_continuation) {

  Ast *node = Ast_new(AST_LET);
  node->data.AST_LET.binding = name;
  ast_copy_loc(node, name);
  if (expr == NULL) {
    return node;
  }

  if (expr->tag == AST_LAMBDA) {
    if (!ylc_config.test_mode &&
        strncmp(name->data.AST_IDENTIFIER.value, "test_", 5) == 0) {
      return ast_void();
    }

    const char *chars = name->data.AST_IDENTIFIER.value;
    int length = name->data.AST_IDENTIFIER.length;
    uint64_t hash = hash_string(chars, length);
    ObjString fn_name = {
        .chars = chars,
        .length = length,
        .hash = hash,
    };
    expr->data.AST_LAMBDA.fn_name = fn_name;
  }
  node->data.AST_LET.expr = expr;
  node->data.AST_LET.in_expr = in_continuation;
  // print_ast(node);
  return node;
}

Ast *ast_test_module(Ast *expr) {
  if (!ylc_config.test_mode) {
    // Keep parsing structurally valid while excluding tests from normal mode.
    return ast_void();
  }
  Ast *id = ast_identifier((ObjString){"test", 4});
  Ast *node = ast_let(id, expr, NULL);
  ast_copy_loc(node, expr);
  return node;
}

char *prepend_current_directory(const char *filename) {
  if (filename == NULL) {
    return NULL;
  }

  if (strncmp(filename, "./", 2) == 0) {
    // If it does, just return a copy of the original string
    return strdup(filename);
  } else {
    // If it doesn't, allocate memory for the new string
    char *new_filename =
        malloc(strlen(filename) + 3); // 2 for "./" and 1 for null terminator
    if (new_filename == NULL) {
      return NULL; // Memory allocation failed
    }

    // Construct the new string
    strcpy(new_filename, "./");
    strcat(new_filename, filename);

    return new_filename;
  }
}

Ast *parse_input(char *input, const char *dirname) {
  Ast *prev = NULL;

  if (pctx.ast_root != NULL && pctx.ast_root->data.AST_BODY.len > 0) {
    prev = pctx.ast_root;
  }

  pctx.ast_root = Ast_new(AST_BODY);
  pctx.ast_root->data.AST_BODY.len = 0;
  pctx.ast_root->data.AST_BODY.stmts = NULL;
  pctx.ast_root->data.AST_BODY.tail = NULL;
  pctx.import_current_dir = dirname;

  // _cur_script = "tmp.ylc";
  // _cur_script_content = input;
  yy_scan_string(input); // Set the input for the lexer
  parse_clear_error();
  parse_indexed(input);

  Ast *res = pctx.ast_root;

  if (prev != NULL) {
    pctx.ast_root = prev;
  }
  return res;
}

static void reset_parser_position(void) {
  // Each document starts outside strings, including after an aborted parse.
  lexer_reset();
  yylineno = 1;
  yycolumn = 1;
  yyabsoluteoffset = 0;
  yyprevoffset = 0;
}

static Ast *parse_buffer(const char *filename, const char *input,
                         parse_error_mode mode) {
  char *current_dir = get_dirname(filename);

  pctx = (ParsingContext){
      .filename = filename,
      .import_current_dir = current_dir,
      .cur_script = (char *)filename,
      .cur_script_content = input,
      .custom_binops = NULL,
      .process_imports = true,
      .error_mode = mode,
  };

  YY_BUFFER_STATE new_buffer = yy_scan_string((char *)input);
  reset_parser_position();
  // Root diagnostics must refer to this input, including empty/error parses.
  Ast *ast_root = Ast_new(AST_BODY);
  ast_root->data.AST_BODY.len = 0;
  ast_root->data.AST_BODY.stmts = NULL;
  ast_root->data.AST_BODY.tail = NULL;

  pctx.ast_root = ast_root;
  ast_set_loc(ast_root, 1, 1, 1, 1);
  parse_clear_error();
  int status = parse_indexed(input);
  if (status != 0 && pctx.recovery_root) {
    pctx.ast_root = parse_stmt_list(pctx.ast_root, pctx.recovery_root);
  }
  yy_delete_buffer(new_buffer);
  return pctx.ast_root;
}

Ast *parse_input_buffer(const char *filename, const char *input) {
  return parse_buffer(filename, input, PARSE_STRICT);
}

Ast *parse_input_recover(const char *filename, const char *input) {
  return parse_buffer(filename, input, PARSE_RECOVER);
}

static bool is_operator_name(const char *id) {
  static const char operator_chars[] = "$*+-/=>@^|%<~&!.:?";

  return id && id[0] != '\0' && strchr(operator_chars, id[0]) != NULL;
}

static bool is_builtin_operator(const char *id) {
  static const char *const names[] = {"+",  "-",  "*",  "/",  "%",  "<",  ">",
                                      "&&", "||", ">=", "<=", "!=", "==", "|>",
                                      ":",  "..", "::", "=",  "!"};
  size_t count = sizeof(names) / sizeof(names[0]);

  for (size_t i = 0; i < count; i++) {
    if (strcmp(id, names[i]) == 0) {
      return true;
    }
  }

  return false;
}

bool is_custom_binop(const char *id) {
  custom_binops_t *bb = pctx.custom_binops;
  while (bb) {

    if (!bb->binop || bb->binop[0] == '\0') {
      return false;
    }

    if (strcmp(id, bb->binop) == 0) {
      return true;
    }
    bb = bb->next;
  }

  return is_operator_name(id) && !is_builtin_operator(id);
}

Ast *ast_application(Ast *func, Ast *arg) {

  if (func->tag == AST_APPLICATION &&
      !(func->data.AST_APPLICATION.function->tag == AST_IDENTIFIER &&
        strcmp(func->data.AST_APPLICATION.function->data.AST_IDENTIFIER.value,
               "array_at") == 0 &&
        func->data.AST_APPLICATION.len == 2)) {

    if (arg->tag == AST_IDENTIFIER &&
        is_custom_binop(arg->data.AST_IDENTIFIER.value)) {

      Ast *app = Ast_new(AST_APPLICATION);
      app->data.AST_APPLICATION.function = arg;
      app->data.AST_APPLICATION.args = func;
      app->data.AST_APPLICATION.len = 1;
      ast_copy_loc(app, func);
      return app;
    }

    Ast *args = func->data.AST_APPLICATION.args;
    func->data.AST_APPLICATION.len++;
    int len = func->data.AST_APPLICATION.len;

    func->data.AST_APPLICATION.args = prealloc(args, sizeof(Ast) * len);
    func->data.AST_APPLICATION.args[len - 1] = *arg;

    return func;
  }

  if (arg->tag == AST_IDENTIFIER &&
      is_custom_binop(arg->data.AST_IDENTIFIER.value)) {

    Ast *app = Ast_new(AST_APPLICATION);
    app->data.AST_APPLICATION.function = arg;
    app->data.AST_APPLICATION.args = palloc(sizeof(Ast));
    app->data.AST_APPLICATION.args[0] = *func;
    app->data.AST_APPLICATION.len = 1;
    ast_copy_loc(app, func);

    return app;
  }

  Ast *app = Ast_new(AST_APPLICATION);
  app->data.AST_APPLICATION.function = func;
  app->data.AST_APPLICATION.args = palloc(sizeof(Ast));
  app->data.AST_APPLICATION.args[0] = *arg;
  app->data.AST_APPLICATION.len = 1;
  ast_copy_loc(app, func);

  return app;
}

Ast *ast_lambda(Ast *lambda, Ast *body) {
  if (lambda == NULL) {
    lambda = Ast_new(AST_LAMBDA);
    lambda->data.AST_LAMBDA.params = NULL;
    lambda->data.AST_LAMBDA.len = 0;
    lambda->data.AST_LAMBDA.num_closure_free_vars = 0;
    lambda->data.AST_LAMBDA.num_closed_vals = 0;
    lambda->data.AST_LAMBDA.type_annotations = NULL;
    lambda->data.AST_LAMBDA.fn_name = (ObjString){0};

    // int num_closure_free_vars;
    // size_t len;
    // AstList *params;
    // ObjString fn_name;
    // Ast *body;
    // AstList *type_annotations;
    // bool is_coroutine;
    // int num_yields;
    // AstList *yield_boundary_crossers;
    // int num_yield_boundary_crossers;
    // AstList *closed_vals;
    // int num_closed_vals;
  }

  if (body->tag != AST_BODY) {
    body->is_body_tail = true;
  }

  lambda->data.AST_LAMBDA.body = body;
  if (lambda->data.AST_LAMBDA.params && lambda->data.AST_LAMBDA.params->ast) {
    ast_copy_loc(lambda, lambda->data.AST_LAMBDA.params->ast);
  } else {
    ast_copy_loc(lambda, body);
  }

  // if (lambda->data.AST_LAMBDA.body->tag == AST_BODY) {
  //   body_tail(lambda->data.AST_LAMBDA.body)->is_body_tail = true;
  // } else {
  //   lambda->data.AST_LAMBDA.body->is_body_tail = true;
  // }

  return lambda;
}

AstList *ast_list_extend_left(AstList *list, Ast *n) {
  AstList *new_list = palloc(sizeof(AstList));
  *new_list = (AstList){n, list};
  return new_list;
}

AstList *ast_list_extend_right(AstList *list, Ast *n) {
  if (list == NULL) {
    AstList *list = palloc(sizeof(AstList));
    *list = (AstList){n, NULL};
    return list;
  }

  AstList *l = list;

  while (l->next != NULL) {
    l = l->next;
  }

  AstList *tail = palloc(sizeof(AstList));
  *tail = (AstList){n, NULL};
  l->next = tail;

  return list;
}

Ast *ast_void_lambda(Ast *body) {
  Ast *lambda = Ast_new(AST_LAMBDA);
  lambda->data.AST_LAMBDA.params = ast_list_extend_left(NULL, ast_void());
  lambda->data.AST_LAMBDA.len = 1;
  lambda->data.AST_LAMBDA.type_annotations = NULL;
  lambda->data.AST_LAMBDA.body = body;
  ast_copy_loc(lambda, body);
  return lambda;
}

Ast *ast_arg_list(Ast *arg_id, Ast *def) {
  Ast *lambda = Ast_new(AST_LAMBDA);

  lambda->data.AST_LAMBDA.len = 1;
  lambda->data.AST_LAMBDA.params = ast_list_extend_right(NULL, arg_id);
  lambda->data.AST_LAMBDA.type_annotations = ast_list_extend_right(NULL, def);

  return lambda;
}

Ast *ast_arg_list_push(Ast *lambda, Ast *arg_id, Ast *def) {

  lambda->data.AST_LAMBDA.len++;
  lambda->data.AST_LAMBDA.params =
      ast_list_extend_right(lambda->data.AST_LAMBDA.params, arg_id);

  lambda->data.AST_LAMBDA.type_annotations = ast_list_extend_right(
      lambda->data.AST_LAMBDA.type_annotations, def ? def : NULL);
  return lambda;
}
Ast *ast_arg_list_default_push(Ast *arg_id, Ast *def) {
  Ast *lambda = Ast_new(AST_LAMBDA);

  lambda->data.AST_LAMBDA.len = 1;
  lambda->data.AST_LAMBDA.params = ast_list_extend_right(NULL, arg_id);
  lambda->data.AST_LAMBDA.type_annotations = ast_list_extend_right(NULL, def);

  return lambda;
}

// Ast *ast_extern_declaration(ObjString extern_name, Ast *lambda,
//                             ObjString return_type) {
//
//   size_t len = lambda->data.AST_LAMBDA.len;
//   ObjString *params = lambda->data.AST_LAMBDA.params;
//
//   lambda->tag = AST_EXTERN_FN_DECLARATION;
//
//   lambda->data.AST_EXTERN_FN_DECLARATION.fn_name = extern_name;
//   lambda->data.AST_EXTERN_FN_DECLARATION.len = len;
//   lambda->data.AST_EXTERN_FN_DECLARATION.params = params;
//   lambda->data.AST_EXTERN_FN_DECLARATION.return_type = return_type;
//   return lambda;
// }

Ast *parse_stmt_list(Ast *stmts, Ast *new_stmt) {

  if (new_stmt == NULL) {
    return stmts;
  }

  if (stmts && stmts->tag == AST_BODY) {
    ast_body_push(stmts, new_stmt);
    return stmts;
  }

  Ast *body = Ast_new(AST_BODY);
  body->data.AST_BODY.len = 0;
  body->data.AST_BODY.stmts = NULL;
  body->data.AST_BODY.tail = NULL;
  ast_body_push(body, stmts);
  ast_body_push(body, new_stmt);
  return body;
}

Ast *ast_void() { return Ast_new(AST_VOID); }

Ast *ast_string(ObjString lex_string) {
  Ast *s = Ast_new(AST_STRING);
  s->data.AST_STRING.value = lex_string.chars;
  s->data.AST_STRING.length = lex_string.length;
  return s;
}

Ast *parse_fstring_expr(Ast *list) {
  bool text_only = true;
  size_t length = 0;

  for (int i = 0; i < list->data.AST_LIST.len; i++) {
    Ast *item = list->data.AST_LIST.items + i;
    if (item->tag != AST_STRING) {
      text_only = false;
      break;
    }

    length += (size_t)item->data.AST_STRING.length;
  }

  if (text_only) {
    char *chars = palloc(length + 1);
    size_t offset = 0;

    for (int i = 0; i < list->data.AST_LIST.len; i++) {
      Ast *item = list->data.AST_LIST.items + i;
      size_t item_length = (size_t)item->data.AST_STRING.length;
      memcpy(chars + offset, item->data.AST_STRING.value, item_length);
      offset += item_length;
    }

    chars[length] = '\0';
    return ast_string(
        (ObjString){chars, (int)length, hash_string(chars, (int)length)});
  }

  list->tag = AST_FMT_STRING;
  for (int i = 0; i < list->data.AST_LIST.len; i++) {
    Ast *item = list->data.AST_LIST.items + i;
    if (item->tag != AST_STRING) {
      // print_ast(item);
      Ast it = *item;
      Ast *arg = palloc(sizeof(Ast) * 1);
      *arg = it;
      *item = (Ast){
          AST_APPLICATION,
          .data = {.AST_APPLICATION = {.function = ast_identifier((ObjString){
                                           .chars = "str", .length = 3}),
                                       .args = arg,
                                       .len = 1}}};
    }
  }
  return list;
}
Ast *parse_format_expr(ObjString fstring) {
  // TODO: split fstring on { & } and create concatenation expression with
  // identifiers in between { & }
  // eg `hello {x} and {y}` -> "hello " + (str x) + " and " + (str y)

  // int seg_start = 0;
  // ObjString segment = {.chars = fstring.chars + seg_start};
  //
  // for (int i = 0; i < fstring.length; i++) {
  //   const char *curs = fstring.chars + i;
  //   if (*curs == '{') {
  //     if (i == 0) {
  //     } else if (*(fstring.chars + i - 1) != '\\') {
  //       int len = i - seg_start;
  //       segment.length = len - 1;
  //       Ast *str_segment = ast_string(segment);
  //
  //       seg_start = i;
  //     } else {
  //       continue;
  //     }
  //   } else if (*curs == '}' && i != 0 && *(fstring.chars + i - 1) != '\\') {
  //     segment = (ObjString){.chars = fstring.chars + i + 1};
  //     seg_start = i;
  //   } else if (i == fstring.length - 1) {
  //     int len = i - seg_start;
  //     segment.length = len;
  //     Ast *str_segment = ast_string(segment);
  //   }
  // }
  //
  // Ast *fmt_args = ast_arg_list(
  //     ast_identifier((ObjString){.chars = "fmt_string", .length = 10}),
  //     NULL);

  // Ast *fmt_lambda = Ast_new(AST_LAMBDA);

  // while (*ch != '\0') {
  //   ch++;
  // }

  // struct AST_APPLICATION {
  //   Ast *function;
  //   Ast **args;
  //   int len;
  //   // size_t num_args;
  // } AST_APPLICATION;

  return ast_string(fstring);
}
Ast *parse_fstring(ObjString fstring) {
  // Remove backticks
  char *content = strndup(fstring.chars + 1, fstring.length - 2);
  int content_length = fstring.length - 2;

  Ast *result = ast_empty_list();
  char *current = content;
  char *end = content + content_length;

  while (current < end) {
    char *next_brace = strchr(current, '{');

    if (next_brace == NULL) {
      // No more expressions, add the rest as a string
      ObjString str = {current, end - current,
                       hash_string(current, end - current)};

      result = ast_list_push(result, ast_string(str));
      break;
    }

    if (next_brace > current) {
      // Add the text before the brace as a string
      ObjString str = {current, next_brace - current,
                       hash_string(current, next_brace - current)};
      result = ast_list_push(result, ast_string(str));
    }

    // Find the closing brace
    char *closing_brace = strchr(next_brace + 1, '}');
    if (closing_brace == NULL) {
      yyerror("Unclosed brace in interpolated string");
      free(content);
      return NULL;
    }

    // Parse the expression inside the braces
    *closing_brace = '\0'; // Temporarily null-terminate the expression
    // YY_BUFFER_STATE buffer = yy_scan_string(next_brace + 1);
    // Ast *expr = parse_expression(); // You'll need to implement this function
    // yy_delete_buffer(buffer);
    *closing_brace = '}'; // Restore the closing brace

    // result = ast_list_push(result, expr);

    current = closing_brace + 1;
  }

  free(content);
  return result;
}

Ast *ast_empty_list() {
  Ast *l = Ast_new(AST_LIST);
  l->data.AST_LIST.len = 0;
  l->data.AST_LIST.items = NULL;
  return l;
}

Ast *ast_typed_empty_list(ObjString id) {
  Ast *l = Ast_new(AST_EMPTY_CONTAINER);
  l->data.AST_EMPTY_LIST.type_id = id;
  return l;
}

Ast *ast_empty_array() {
  Ast *l = Ast_new(AST_ARRAY);
  l->data.AST_LIST.len = 0;
  l->data.AST_LIST.items = NULL;
  return l;
}

Ast *ast_list(Ast *val) {
  Ast *l = Ast_new(AST_LIST);
  l->data.AST_LIST.len = 1;
  l->data.AST_LIST.items = val;
  return l;
}

Ast *ast_list_push(Ast *list, Ast *val) {
  if (!val) {
    return list;
  }
  Ast *items = list->data.AST_LIST.items;
  list->data.AST_LIST.len++;
  int len = list->data.AST_LIST.len;

  list->data.AST_LIST.items = prealloc(items, sizeof(Ast) * len);
  list->data.AST_LIST.items[len - 1] = *val;
  return list;
}
Ast *ast_list_to_array(Ast *list) {
  list->tag = AST_ARRAY;
  return list;
}

Ast *ast_match(Ast *expr, Ast *match) {
  match->data.AST_MATCH.expr = expr;
  return match;
}
Ast *ast_match_branches(Ast *match, Ast *expr, Ast *result) {
  // if (result->tag == AST_BODY) {
  //   body_tail(result)->is_body_tail = true;
  // } else {
  //   result->is_body_tail = true;
  // }
  if (match == NULL) {
    match = Ast_new(AST_MATCH);
    match->data.AST_MATCH.branches = palloc(sizeof(Ast) * 2);
    match->data.AST_MATCH.branches[0] = *expr;
    match->data.AST_MATCH.branches[1] = *result;
    match->data.AST_MATCH.len = 1;
    return match;
  }

  Ast *branches = match->data.AST_MATCH.branches;
  // ite->data.AST_LIST.len++;
  match->data.AST_MATCH.len++;
  int len = match->data.AST_MATCH.len;

  match->data.AST_MATCH.branches = prealloc(branches, sizeof(Ast) * len * 2);
  match->data.AST_MATCH.branches[len * 2 - 2] = *expr;
  match->data.AST_MATCH.branches[len * 2 - 1] = *result;

  return match;
}

Ast *ast_if_else(Ast *cond, Ast *then, Ast *elze) {

  if (elze == NULL) {
    Ast *match = Ast_new(AST_MATCH);
    match->data.AST_MATCH.branches = palloc(sizeof(Ast) * 2);
    match->data.AST_MATCH.branches[0] =
        (Ast){AST_BOOL, .data = {.AST_BOOL = {.value = true}}};
    match->data.AST_MATCH.branches[1] = *then;
    match->data.AST_MATCH.len = 1;
    match->data.AST_MATCH.expr = cond;
    match->data.AST_MATCH.allow_no_match = true;
    return match;
  }

  Ast *match = Ast_new(AST_MATCH);
  match->data.AST_MATCH.branches = palloc(sizeof(Ast) * 4);
  match->data.AST_MATCH.branches[0] =
      (Ast){AST_BOOL, .data = {.AST_BOOL = {.value = true}}};
  match->data.AST_MATCH.branches[1] = *then;

  match->data.AST_MATCH.branches[2] =
      (Ast){AST_BOOL, .data = {.AST_BOOL = {.value = false}}};
  match->data.AST_MATCH.branches[3] = *elze;
  match->data.AST_MATCH.len = 2;
  match->data.AST_MATCH.expr = cond;
  match->data.AST_MATCH.allow_no_match = false;
  return match;
}

Ast *ast_tuple(Ast *list) {
  // if (list->tag == AST_LIST && list->data.AST_LIST.len == 1) {
  //   return list->data.AST_LIST.items;
  // }
  // print_ast(list);

  if (list->tag == AST_LIST) {

    list->tag = AST_TUPLE;
    // Ast **members = list->data.AST_TUPLE.members;
    // list->data.AST_TUPLE;
    return list;
  }
  return NULL;
}

Ast *ast_extern_fn(ObjString name, Ast *signature) {

  Ast *extern_fn = Ast_new(AST_EXTERN_FN);
  extern_fn->data.AST_EXTERN_FN.signature_types =
      ast_fn_signature_of_list(signature);
  extern_fn->data.AST_EXTERN_FN.fn_name = name;

  // Ast *l = signature;
  // int len = 0;
  // while (l->tag == AST_LIST || l->tag == AST_FN_SIGNATURE) {
  //   l = l->data.AST_LIST.items + 1;
  //   len++;
  // }
  // len++;
  //
  // Ast *items = palloc(sizeof(Ast) * len);
  // int i = 0;
  // l = signature;
  // while (l->tag == AST_LIST || l->tag == AST_FN_SIGNATURE) {
  //   *(items + i) = *l->data.AST_LIST.items;
  //   l = l->data.AST_LIST.items + 1;
  //   i++;
  // }
  // *(items + i) = *l;
  // Ast *sig_list = Ast_new(AST_LIST);
  // sig_list->data.AST_LIST.items = items;
  // sig_list->data.AST_LIST.len = len;
  // sig_list->tag = AST_FN_SIGNATURE;
  // extern_fn->data.AST_EXTERN_FN.signature_types = sig_list;

  return extern_fn;
}

Ast *ast_assoc(Ast *l, Ast *r) { return ast_let(l, r, NULL); }

Ast *ast_list_prepend(Ast *item, Ast *rest) {
  return ast_binop(TOKEN_DOUBLE_COLON, item, rest);
}

Ast *typed_arg_list(Ast *list, Ast *item) {
  if (list == NULL) {
    return ast_list(item);
  } else if (list->tag == AST_LIST && item != NULL) {
    return ast_list_push(list, item);
  }
  return NULL;
}

Ast *extern_typed_signature(Ast *item) {
  if (item->tag == AST_VOID) {
    return NULL;
  }
  return ast_list(item);
}

Ast *extern_typed_signature_push(Ast *sig, Ast *item) {
  if (sig == NULL) {
    return ast_list(item);
  }
  ast_list_push(sig, item);
  return sig;
}

bool ast_is_placeholder_id(Ast *ast) {
  if (ast->tag != AST_IDENTIFIER) {
    return false;
  }

  if (ast->data.AST_IDENTIFIER.length == 1 &&
      *(ast->data.AST_IDENTIFIER.value) == '_') {
    return true;
  }

  return false;
}

int get_let_binding_name(Ast *ast, ObjString *name) {
  Ast *binding = ast->data.AST_LET.binding;
  if (binding->tag != AST_IDENTIFIER) {
    return 1;
  }

  const char *chars = binding->data.AST_IDENTIFIER.value;
  int length = binding->data.AST_IDENTIFIER.length;
  *name = (ObjString){
      .chars = chars, .length = length, .hash = hash_string(chars, length)};
  return 0;
}

Ast *ast_placeholder() {
  char *c = palloc(sizeof(char) * 2);
  *c = '_';
  return ast_identifier((ObjString){.chars = c, .length = 1});
}

Ast *ast_record_access(Ast *record, Ast *member) {
  Ast *rec_access = Ast_new(AST_RECORD_ACCESS);
  rec_access->data.AST_RECORD_ACCESS.record = record;
  rec_access->data.AST_RECORD_ACCESS.member = member;
  rec_access->data.AST_RECORD_ACCESS.index = -1;
  ast_copy_loc(rec_access, record);
  return rec_access;
}

Ast *ast_char(char ch) {
  // printf("create ast char %c\n", ch);
  Ast *a = Ast_new(AST_CHAR);
  a->data.AST_CHAR.value = ch;
  return a;
}

Ast *ast_sequence(Ast *seq, Ast *new) {
  if (seq->tag == AST_BODY) {
    ast_body_push(seq, new);
    return seq;
  }

  Ast *body = Ast_new(AST_BODY);
  body->data.AST_BODY.len = 0;
  body->data.AST_BODY.stmts = NULL;
  body->data.AST_BODY.tail = NULL;
  ast_body_push(body, seq);
  ast_body_push(body, new);
  return body;
}

Ast *ast_fn_sig(Ast *a, Ast *b) {
  a = ast_list(a);
  ast_list_push(a, b);
  // a->tag = AST_FN_SIGNATURE;
  return a;
}
Ast *ast_fn_sig_push(Ast *tuple, Ast *mem) {

  Ast *tup = ast_list_push(tuple, mem);
  return tup;
}

Ast *ast_tuple_type(Ast *a, Ast *b) {
  a = ast_list(a);
  ast_list_push(a, b);
  a->tag = AST_TUPLE;
  return a;
}
Ast *ast_tuple_type_push(Ast *tuple, Ast *mem) {
  Ast *tup = ast_list_push(tuple, mem);
  tup->tag = AST_TUPLE;
  return tup;
}

Ast *ast_tuple_type_single(Ast *a) {
  a = ast_list(a);
  a->tag = AST_TUPLE;
  return a;
}

Ast *ast_cons_decl(token_type op, Ast *left, Ast *right) {

  Ast *node = Ast_new(AST_BINOP);
  node->data.AST_BINOP.op = op;
  node->data.AST_BINOP.left = left;
  node->data.AST_BINOP.right = right;
  return node;
}

Ast *ast_match_guard_clause(Ast *expr, Ast *guard) {
  Ast *node = Ast_new(AST_MATCH_GUARD_CLAUSE);

  node->data.AST_MATCH_GUARD_CLAUSE.test_expr = expr;
  node->data.AST_MATCH_GUARD_CLAUSE.guard_expr = guard;
  return node;
}

// Prints the source line of `ast`, continuing the current output line, then
// a caret under the culprit column padded by `caret_pad` (the width of
// whatever prefix precedes the source, e.g. the error header).
void print_source_caret(Ast *ast, int caret_pad) {
  loc_info *loc = ast->loc_info;
  if (!loc || !loc->src_content) {
    return;
  }

  const char *start = loc->src_content;
  const char *offset = start + loc->absolute_offset;

  // Guard against going before the start of the string
  while (offset > start && *offset != '\n') {
    offset--;
  }

  if (offset > start) {
    offset++; // Move past the newline if we found one
  }

  // Print the line
  while (*offset && *offset != '\n') {
    fputc(*offset, stderr);
    offset++;
  }
  fprintf(stderr, "\n");

  fprintf(stderr, "%*s", caret_pad + loc->col - 1, "");
  fprintf(stderr, "^");
  fprintf(stderr, "\n");
}

void print_location(Ast *ast) {
  loc_info *loc = ast->loc_info;
  if (!loc || !loc->src_file || !loc->src_content) {
    print_ast_err(ast);
    return;
  }
  fprintf(stderr, "%s %d:%d\n", loc->src_file, loc->line, loc->col);
  print_source_caret(ast, 0);
}

Ast *ast_yield(Ast *expr) {
  Ast *y = Ast_new(AST_YIELD);
  y->data.AST_YIELD.expr = expr;
  return y;
}
Ast *ast_await(Ast *expr) {
  // expr = ast_application(
  //     // expr, ast_application(ast_identifier((ObjString){.chars =
  //     "cor_current",
  //     //                                                  .length = 11}),
  //     //                       ast_void()));
  // return ast_yield(expr);
  return ast_application(ast_identifier((ObjString){.chars = "await"}), expr);
}

Ast *ast_yield_end() {
  Ast *y = Ast_new(AST_YIELD);
  y->data.AST_YIELD.expr = NULL;
  return y;
}
Ast *ast_thunk_expr(Ast *expr) {
  Ast *thunk = ast_lambda(ast_arg_list(ast_void(), NULL), expr);
  // printf("thunk???\n");
  // print_ast(thunk);
  return thunk;
}

Ast *ast_spread_operator(Ast *expr) {
  Ast *spread = Ast_new(AST_SPREAD_OP);
  spread->data.AST_SPREAD_OP.expr = expr;
  return spread;
}
Ast *ast_fn_signature_of_list(Ast *l) {
  l->tag = AST_FN_SIGNATURE;
  return l;
}

Ast *ast_implements(ObjString type, ObjString trait) {
  Ast *impl_expr = Ast_new(AST_IMPLEMENTS);
  impl_expr->data.AST_IMPLEMENTS.type_id = type;
  impl_expr->data.AST_IMPLEMENTS.trait_id = trait;
  return impl_expr;
}

AstVisitor *ast_visit(Ast *ast, AstVisitor *visitor) {
  switch (ast->tag) {
  case AST_INT: {
    visitor->visit_int ? visitor->visit_int(ast, visitor)
                       : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_DOUBLE: {
    visitor->visit_double ? visitor->visit_double(ast, visitor)
                          : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_STRING: {
    visitor->visit_string ? visitor->visit_string(ast, visitor)
                          : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_CHAR: {
    visitor->visit_char ? visitor->visit_char(ast, visitor)
                        : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_BOOL: {
    visitor->visit_bool ? visitor->visit_bool(ast, visitor)
                        : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_VOID: {
    visitor->visit_void ? visitor->visit_void(ast, visitor)
                        : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_ARRAY: {
    visitor->visit_array ? visitor->visit_array(ast, visitor)
                         : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_LIST: {
    visitor->visit_list ? visitor->visit_list(ast, visitor)
                        : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_TUPLE: {
    visitor->visit_tuple ? visitor->visit_tuple(ast, visitor)
                         : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_TYPE_DECL: {
    visitor->visit_type_decl ? visitor->visit_type_decl(ast, visitor)
                             : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_FMT_STRING: {
    visitor->visit_fmt_string ? visitor->visit_fmt_string(ast, visitor)
                              : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_BODY: {
    visitor->visit_body ? visitor->visit_body(ast, visitor)
                        : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_IDENTIFIER: {
    visitor->visit_identifier ? visitor->visit_identifier(ast, visitor)
                              : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_APPLICATION: {
    visitor->visit_application ? visitor->visit_application(ast, visitor)
                               : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_LET: {
    visitor->visit_let ? visitor->visit_let(ast, visitor)
                       : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_LAMBDA: {
    visitor->visit_lambda ? visitor->visit_lambda(ast, visitor)
                          : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_MATCH: {
    visitor->visit_match ? visitor->visit_match(ast, visitor)
                         : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_EXTERN_FN: {
    visitor->visit_extern_fn ? visitor->visit_extern_fn(ast, visitor)
                             : visitor->visit_default(ast, visitor);
    break;
  }
  case AST_YIELD: {
    visitor->visit_yield ? visitor->visit_yield(ast, visitor)
                         : visitor->visit_default(ast, visitor);
    break;
  }
  default: {
    visitor->visit_default(ast, visitor);
  }
  }

  return visitor;
}

Ast *ast_module(Ast *lambda) {
  lambda->tag = AST_MODULE;
  return lambda;
}

// Function to save current parsing context
static ParsingContext save_parsing_context() {
  pctx.ast_root = pctx.ast_root; // Sync global ast_root to context
  return pctx;
}

// Function to restore parsing context
static void restore_parsing_context(ParsingContext ctx) { ctx = ctx; }

static bool path_has_url_scheme(const char *path) {
  return path &&
         (strncmp(path, "http://", 7) == 0 ||
          strncmp(path, "https://", 8) == 0 || strncmp(path, "ylc://", 6) == 0);
}

char *check_path(char *fully_qualified_name, char *rel_path) {
  if (path_has_url_scheme(fully_qualified_name)) {
    return fully_qualified_name;
  }

  if (access(fully_qualified_name, F_OK) != 0 &&
      (ylc_config.base_libs_dir != NULL)) {

    char *new_filename =
        malloc(sizeof(char) *
               (strlen(rel_path) + strlen(ylc_config.base_libs_dir) + 2));

    sprintf(new_filename, "%s/%s", ylc_config.base_libs_dir, rel_path);
    fully_qualified_name = new_filename;

    if (path_has_url_scheme(fully_qualified_name)) {
      return fully_qualified_name;
    }

    if (access(fully_qualified_name, F_OK) != 0) {
      return NULL;
    }
  }

  return fully_qualified_name;
}

Ast *ast_range_expression(Ast *from, Ast *to) {
  Ast *range = Ast_new(AST_RANGE_EXPRESSION);
  range->data.AST_RANGE_EXPRESSION.from = from;
  range->data.AST_RANGE_EXPRESSION.to = to;
  return range;
}

Ast *ast_for_loop(Ast *binding, Ast *iter_expr, Ast *body) {
  Ast *loop = Ast_new(AST_LOOP);
  loop->data.AST_LET.binding = binding;
  loop->data.AST_LET.expr = iter_expr;
  loop->data.AST_LET.in_expr = body;
  return loop;
}

Ast *ast_assignment(Ast *var, Ast *val) {
  return ast_binop(TOKEN_ASSIGNMENT, var, val);
}

Ast *ast_trait_impl(ObjString trait_name, ObjString type_name, Ast *module) {
  module->data.AST_LAMBDA.fn_name = trait_name;
  Ast *trait_impl = Ast_new(AST_TRAIT_IMPL);
  trait_impl->data.AST_TRAIT_IMPL.trait_name = trait_name;
  trait_impl->data.AST_TRAIT_IMPL.type = type_name;
  trait_impl->data.AST_TRAIT_IMPL.impl = module;
  return trait_impl;
}

Ast *body_tail(Ast *body) {
  Ast *last = body->data.AST_BODY.tail->ast;
  return last;
}

void yypush_buffer_state(YY_BUFFER_STATE buffer);
void yypop_buffer_state(void);
YY_BUFFER_STATE yy_create_buffer(FILE *file, int size);

YY_BUFFER_STATE read_script_to_buf(const char *filename) {

  FILE *fp = fopen(filename, "r");
  if (fp == NULL) {
    fprintf(stderr, "Error opening file: %s\n", filename);
    return NULL;
  }

  fseek(fp, 0, SEEK_END); // Move the file pointer to the end of the file
  long fsize = ftell(fp); // Get the position, which is the file size
  rewind(fp);
  return yy_create_buffer(fp, fsize);
}

Ast *parse_input_script(const char *filename) {

  char *fcontent = read_script(filename);
  if (!fcontent) {
    fprintf(stderr, "Error: failed reading input %s\n", filename);
    return NULL;
  }

  char *current_dir = get_dirname(filename);
  const char *input = fcontent;

  // Set up new parsing context
  pctx = (ParsingContext){
      .filename = filename,
      .import_current_dir = current_dir,
      .cur_script = filename,
      .cur_script_content = input,
  };

  // Create and switch to new buffer for parsing imported file
  YY_BUFFER_STATE new_buffer = yy_scan_string((char *)input);

  // Parse the input
  reset_parser_position();
  // Root diagnostics must refer to this input, including empty/error parses.
  Ast *ast_root = Ast_new(AST_BODY);
  ast_root->data.AST_BODY.len = 0;
  ast_root->data.AST_BODY.stmts = NULL;
  ast_root->data.AST_BODY.tail = NULL;

  pctx.ast_root = ast_root;
  ast_set_loc(ast_root, 1, 1, 1, 1);
  parse_clear_error();
  parse_indexed(input);

  // Save the result
  Ast *result = pctx.ast_root;
  return result;
}

static long long offset_for_line(const char *src, int target_line) {
  if (!src || target_line <= 1) {
    return 0;
  }

  long long offset = 0;
  int line = 1;
  while (src[offset] != '\0' && line < target_line) {
    if (src[offset] == '\n') {
      line++;
    }
    offset++;
  }

  return offset;
}

static void line_col_for_offset(const char *src, long long offset,
                                int *line_out, int *col_out) {
  int line = 1;
  int col = 1;
  for (long long i = 0; i < offset && src[i] != '\0'; i++) {
    if (src[i] == '\n') {
      line++;
      col = 1;
    } else {
      col++;
    }
  }

  *line_out = line;
  *col_out = col;
}

bool find_top_level_range_at_line(Ast *root, const char *src, int line,
                                  source_range *out_range) {
  if (!root || root->tag != AST_BODY || !src || !out_range) {
    return false;
  }

  long long cursor_offset = offset_for_line(src, line);
  AstList *stmt = root->data.AST_BODY.stmts;

  while (stmt != NULL) {
    Ast *current = stmt->ast;
    if (!current || !current->loc_info) {
      stmt = stmt->next;
      continue;
    }

    long long start = current->loc_info->absolute_offset;
    long long end = stmt->next && stmt->next->ast && stmt->next->ast->loc_info
                        ? stmt->next->ast->loc_info->absolute_offset
                        : (long long)strlen(src);

    if (cursor_offset >= start && cursor_offset < end) {
      out_range->start_offset = start;
      out_range->end_offset = end;
      line_col_for_offset(src, start, &out_range->start_line,
                          &out_range->start_col);
      line_col_for_offset(src, end, &out_range->end_line, &out_range->end_col);
      return true;
    }

    stmt = stmt->next;
  }

  return false;
}

Ast *ast_import_from_uri(ObjString uri, bool import_all) {
  printf("import from uri %s\n", uri.chars);
  return NULL;
}

Ast *ast_import_stmt(ObjString path_identifier, bool import_all) {
  char *mod_name = path_identifier.chars;
  const char *mod_id_chars = get_mod_name_from_path_identifier(mod_name);

  int mod_name_len =
      strlen(pctx.import_current_dir) + 1 + strlen(mod_name) + 4 + 1;
  char *fully_qualified_name = malloc(sizeof(char) * mod_name_len);
  int rel_path_size = strlen(mod_name) + 5;
  char *rel_path = malloc(sizeof(char) * rel_path_size);

  sprintf(rel_path, "%s.ylc", mod_name);

  snprintf(fully_qualified_name, mod_name_len, "%s/%s.ylc",
           pctx.import_current_dir, mod_name);

  fully_qualified_name = normalize_path(fully_qualified_name);
  fully_qualified_name = check_path(fully_qualified_name, rel_path);
  // Base-directory fallback must share the same identity as relative imports.
  if (fully_qualified_name && !path_has_url_scheme(fully_qualified_name)) {
    // Absolute lexical paths share prompt/script identities without resolving symlinks.
    if (fully_qualified_name[0] != '/') {
      char *directory = getcwd(NULL, 0);
      if (directory) {
        char *absolute = malloc(strlen(directory) + strlen(fully_qualified_name) + 2);
        sprintf(absolute, "%s/%s", directory, fully_qualified_name);
        free(directory);
        free(fully_qualified_name);
        fully_qualified_name = absolute;
      }
    }
    char *normalized = normalize_path(fully_qualified_name);
    free(fully_qualified_name);
    fully_qualified_name = normalized;
  }

  if (!fully_qualified_name) {
    Ast *import_ast = Ast_new(AST_IMPORT);
    import_ast->data.AST_IMPORT.identifier = mod_id_chars;
    import_ast->data.AST_IMPORT.import_all = import_all;
    return import_ast;
  }

  if (!get_module(fully_qualified_name)) {
    register_module_ast(fully_qualified_name, NULL);
  }

  Ast *import_ast = Ast_new(AST_IMPORT);
  import_ast->data.AST_IMPORT.identifier = mod_id_chars;
  import_ast->data.AST_IMPORT.fully_qualified_name = fully_qualified_name;
  import_ast->data.AST_IMPORT.import_all = import_all;

  return import_ast;
}
Ast *array_index_expression(Ast *array, Ast *index_expr) {
  if (index_expr->tag == AST_RANGE_EXPRESSION) {

    Ast *e = ast_application(
        ast_application(
            ast_application(
                ast_identifier((ObjString){.chars = "array_range", 11}),
                index_expr->data.AST_RANGE_EXPRESSION.from),
            index_expr->data.AST_RANGE_EXPRESSION.to),
        array);

    return e;
  }
  return ast_application(
      ast_application(ast_identifier((ObjString){.chars = "array_at", 8}),
                      array),
      index_expr);
}

Ast *array_offset_expression(Ast *array, Ast *index_expr) {

  return ast_application(
      ast_application(ast_identifier((ObjString){.chars = "array_offset", 12}),
                      index_expr),
      array);
}

Ast *array_range_expression(Ast *array, Ast *start_expr, Ast *end_expr) {
  Ast *len_expr = ast_application(
      ast_application(ast_identifier((ObjString){.chars = "-", 1}), end_expr),
      start_expr);

  return ast_application(
      ast_application(ast_application(ast_identifier((ObjString){
                                          .chars = "array_range", 11}),
                                      start_expr),
                      len_expr),
      array);
}

Ast *ast_decorated_lambda(ObjString decorator, ObjString binding,
                          Ast *lambda_expr) {
  // printf("decoration\n");
  // print_ast(lambda_expr);

  if (lambda_expr->tag == AST_MODULE) {
    lambda_expr->data.AST_LAMBDA.fn_name = binding;
    Ast *dec_id = ast_identifier(decorator);
    Ast *bind = ast_identifier(binding);
    Ast *let = ast_let(bind, ast_application(dec_id, lambda_expr), NULL);
    return let;
  }
  //   lambda_expr->data.AST_LAMBDA.fn_name = binding;
  //   Ast *dec_id = ast_identifier(decorator);
  //   Ast *bind = ast_identifier(binding);
  //   Ast *let = ast_let(bind, lambda_expr, NULL);
  //   let->data.AST_LET.is_decorated_let = true;
  //   return ast_application(dec_id, let);
  // }

  if (lambda_expr->tag == AST_LAMBDA) {
    // print_ast(lambda_expr);
    lambda_expr->data.AST_LAMBDA.fn_name = binding;
    Ast *dec_id = ast_identifier(decorator);
    Ast *bind = ast_identifier(binding);
    Ast *let = ast_let(bind, ast_application(dec_id, lambda_expr), NULL);
    return let;
  }
  return NULL;
}

Ast *ast_decorated_signature(ObjString decorator, ObjString binding,
                             Ast *signature_expression) {
  if (signature_expression->tag != AST_LIST) {
    return NULL;
  }

  Ast *dec_id = ast_identifier(decorator);
  Ast *bind = ast_identifier(binding);
  Ast *let = ast_let(
      bind,
      ast_application(dec_id, ast_extern_fn(binding, signature_expression)),
      NULL);
  return let;
}
// Ast *array_offset_expression(Ast *array, Ast *index_expr) {
//   printf("Array offset expr\n");
//   return ast_application(
//       ast_application(ast_identifier((ObjString){.chars = "array_offset",
//       12}),
//                       index_expr),
//       array);
// }
//
//
Ast *ast_variadic_expr(Ast *ast) {
  return ast_cons_decl(TOKEN_OF, ast_identifier((ObjString){"Variadic", 8}),
                       ast);
}

Ast *ast_not(Ast *ast) {
  return ast_application(ast_identifier((ObjString){"!", 1}), ast);
}
