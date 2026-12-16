#ifndef _LANG_CONFIG_H
#define _LANG_CONFIG_H
#include <stdbool.h>

#define YLC_OPT_O3 "default<O3>"

typedef struct RTConfig {
  bool interactive_mode;
  bool test_mode;
  bool gui_mode;
  bool debug_codegen;
  bool dump_ir;
  bool dump_ir_pre;
  bool dump_mir;
  bool debug_symbols;
  bool verify_ir;
  bool perceus_rc;
  const char *base_libs_dir;
  const char *import_current_dir;
  const char *opt_level;
  const char **input_scripts;
  int num_input_scripts;
  const char *object_path;

} RTConfig;
extern RTConfig ylc_config;

void print_config();
#endif
