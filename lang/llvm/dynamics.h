#ifndef YLC_DYNAMICS_H
#define YLC_DYNAMICS_H

#include "types/type.h"
#include <llvm-c/Types.h>

LLVMTypeRef dynamic_ref_type(LLVMContextRef ctx);
LLVMValueRef dynamic_box(LLVMBuilderRef builder, Type *type, LLVMValueRef data,
                         LLVMValueRef drop);
LLVMValueRef dynamic_candidate(LLVMBuilderRef builder, Type *type,
                               LLVMValueRef box, LLVMBasicBlockRef fresh);
LLVMValueRef dynamic_access(LLVMBuilderRef builder, Type *type,
                            LLVMTypeRef storage, LLVMValueRef box,
                            LLVMValueRef *swap);
void dynamic_rc(LLVMBuilderRef builder, LLVMValueRef box, LLVMValueRef dup);

#endif
