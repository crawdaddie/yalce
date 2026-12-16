#include "../../lang/runtime/ylc_stdlib.h"

extern void __ylc_main(void);

int main(int argc, char **argv) {
  ylc_set_args(argc - 1, argv + 1);
  __ylc_main();
  return 0;
}
