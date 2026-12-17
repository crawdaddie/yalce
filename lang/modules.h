#ifndef _LANG_MODULES_H
#define _LANG_MODULES_H
#include "ht.h"
#include "parse.h"
#include "types/inference.h"
#include "types/type.h"
extern ht module_registry;
void init_module_registry();

typedef struct {
  Type *type;
  Ast *ast;
  void *ref;
  TypeEnv *env;
  const char *path;
  const char *source; // Optional borrowed snapshot for a compiler session.
  custom_binops_t *custom_binops;
} YLCModule;

int get_import_ref(Ast *ast, void **ref, Ast **module_ast);

void set_import_ref(Ast *ast, void *ref);

YLCModule *get_imported_module(Ast *ast);

bool is_module_ast(Ast *ast);

YLCModule *get_module(const char *key);

bool module_exists(const char *key);
bool register_module_ast(const char *key, Ast *module_ast);

typedef enum { MODULE_LOOKUP, MODULE_CAPTURE } ModuleLoadStage;
typedef bool (*ModuleLoader)(YLCModule *, ModuleLoadStage);
// An optional session loader runs before parsing and before caller inference.
void module_set_loader(ModuleLoader loader);
YLCModule *init_import(YLCModule *mod);

Type *infer_inline_module(Ast *ast, TICtx *ctx);
#endif
