#include "mir_inspect.h"
#include "../types/type_ser.h"
#include "mir_codec.h"

static void print_ref(const MirUnitRef *ref) {
  static const char *kinds[] = {
      "none", "function", "global", "extern", "builtin", "type", "module", "extension"};
  printf("%s", kinds[ref->kind]);
  if (ref->module) {
    printf(" %s", ref->module);
  }
  if (ref->name) {
    printf("::%s", ref->name);
  }
  if (ref->kind == MIR_UNIT_FUNCTION) {
    printf(" #%u", ref->index);
  }
}

static void show_type(const Type *type) {
  if (!type) {
    printf("<no type>");
    return;
  }
  if (type->kind == T_MODULE) {
    printf("Module");
    return;
  }
  print_type_to_stream((Type *)type, stdout);
}

// The codec owns graph validation and lifetime; this layer only formats it.
int mir_inspect_data(const unsigned char *bytes, size_t length,
                     MirInspectMode mode) {
  MirDecoded *decoded = NULL;
  MirUnitStatus status = mir_codec_inspect(bytes, length, &decoded);
  if (status != MIR_UNIT_OK) {
    const char *reason = "invalid or truncated data";
    if (status == MIR_UNIT_UNSUPPORTED) {
      reason = "unsupported references or version";
    }
    if (status == MIR_UNIT_NO_MEMORY) {
      reason = "allocation failed";
    }
    fprintf(stderr, "inspect: module.mir: %s\n", reason);
    return 1;
  }

  const MirUnitView *view = mir_codec_view(decoded);
  printf("Module: %s\nInitializer: function #%u\n", view->identity,
         view->initializer);
  printf("Dependencies (%zu):\n", view->dependency_count);
  for (size_t i = 0; i < view->dependency_count; i++) {
    printf("  ");
    print_ref(&view->dependencies[i]);
    printf("\n");
  }

  printf("Exports (%zu):\n", view->export_count);
  for (size_t i = 0; i < view->export_count; i++) {
    const MirUnitExport *item = &view->exports[i];
    printf("  %s%s%s : ", item->scope ? item->scope : "",
           item->scope ? "/" : "", item->name);
    show_type(item->type);
    printf(" [");
    print_ref(&item->target);
    printf("]\n");
  }

  printf("Functions (%zu):\n", view->function_count);
  for (size_t i = 0; i < view->function_count; i++) {
    const MirUnitFunction *item = &view->functions[i];
    const MirFunction *fn = item->source;
    printf("  #%u %s [%s] : ", item->id, fn->name ? fn->name : "<anonymous>",
           is_generic(fn->type) ? "generic" : "concrete");
    show_type(fn->type);
    printf("\n    owner: %s; definition: ", view->identity);
    print_ref(&item->definition);
    if (item->template_ref.kind != MIR_UNIT_NONE) {
      printf("; specialization of: ");
      print_ref(&item->template_ref);
    }
    printf("\n");
  }

  printf("Globals (%zu):\n", view->global_count);
  for (size_t i = 0; i < view->global_count; i++) {
    printf("  %s : ", view->globals[i].name);
    show_type(view->globals[i].type);
    printf("\n");
  }
  if (mode == MIR_INSPECT_VERBOSE) {
    printf("\nTyped MIR:\n# ylc-mir\n");
    for (size_t i = 0; i < view->function_count; i++) {
      dump_function(stdout, view->functions[i].source);
    }
  }
  mir_codec_free(decoded);
  return 0;
}
