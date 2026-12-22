#include "dynamics.h"
#include "backend_llvm/adt.h"
#include "types/type_hash.h"
#include <llvm-c/Core.h>
#include <stdio.h>

enum { TYPE_ID, DATA, DROP, FIELD_COUNT };

LLVMTypeRef dynamic_ref_type(LLVMContextRef ctx) {
  LLVMTypeRef ptr = LLVMPointerTypeInContext(ctx, 0);
  LLVMTypeRef fields[FIELD_COUNT] = {ptr, ptr, ptr};
  return LLVMStructTypeInContext(ctx, fields, FIELD_COUNT, 0);
}

// Save encodings in objects, never process-local addresses. A module only
// needs to visit the shared table on first use of each structural type.
static LLVMValueRef dynamic_id(LLVMBuilderRef builder, Type *type) {
  TypeHashKey key = {0};
  if (!type || is_generic(type) ||
      type_hash_create(type, &key) != TYPE_HASH_OK) {
    fprintf(stderr, "DynamicRef requires a concrete, encodable type\n");
    return NULL;
  }
  LLVMBasicBlockRef start = LLVMGetInsertBlock(builder);
  LLVMValueRef parent = LLVMGetBasicBlockParent(start);
  LLVMModuleRef module = LLVMGetGlobalParent(parent);
  LLVMContextRef ctx = LLVMGetModuleContext(module);
  LLVMTypeRef ptr = LLVMPointerTypeInContext(ctx, 0);
  LLVMValueRef slot = LLVMGetNamedGlobal(module, key.encoding);
  if (!slot) {
    slot = LLVMAddGlobal(module, ptr, key.encoding);
    LLVMSetLinkage(slot, LLVMPrivateLinkage);
    LLVMSetInitializer(slot, LLVMConstNull(ptr));
  }

  LLVMValueRef cached = LLVMBuildLoad2(builder, ptr, slot, "dyn.cached");
  LLVMSetOrdering(cached, LLVMAtomicOrderingAcquire);
  LLVMBasicBlockRef miss =
      LLVMAppendBasicBlockInContext(ctx, parent, "dyn.intern");
  LLVMBasicBlockRef done =
      LLVMAppendBasicBlockInContext(ctx, parent, "dyn.ready");
  LLVMBuildCondBr(builder, LLVMBuildIsNull(builder, cached, "dyn.cold"), miss,
                  done);

  LLVMPositionBuilderAtEnd(builder, miss);
  LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
  LLVMTypeRef signature =
      LLVMFunctionType(ptr, (LLVMTypeRef[]){ptr, i64}, 2, 0);
  const char *name = "__ylc_intern_type";
  LLVMValueRef intern = LLVMGetNamedFunction(module, name);
  if (!intern) {
    intern = LLVMAddFunction(module, name, signature);
  }
  LLVMValueRef args[] = {
      LLVMBuildGlobalStringPtr(builder, key.encoding, "dyn.type"),
      LLVMConstInt(i64, key.hash, 0)};
  LLVMValueRef resolved =
      LLVMBuildCall2(builder, signature, intern, args, 2, "dyn.resolved");
  LLVMSetOrdering(LLVMBuildStore(builder, resolved, slot),
                  LLVMAtomicOrderingRelease);
  LLVMBuildBr(builder, done);

  LLVMPositionBuilderAtEnd(builder, done);
  LLVMValueRef id = LLVMBuildPhi(builder, ptr, "dyn.id");
  LLVMAddIncoming(id, (LLVMValueRef[]){cached, resolved},
                  (LLVMBasicBlockRef[]){start, miss}, 2);
  type_hash_destroy(&key);
  return id;
}

LLVMValueRef dynamic_box(LLVMBuilderRef builder, Type *type, LLVMValueRef data,
                         LLVMValueRef drop) {
  LLVMValueRef key = dynamic_id(builder, type);
  if (!key || !data || !drop) {
    return NULL;
  }

  LLVMContextRef ctx = LLVMGetTypeContext(LLVMTypeOf(data));
  LLVMValueRef box = LLVMGetUndef(dynamic_ref_type(ctx));
  box = LLVMBuildInsertValue(builder, box, key, TYPE_ID, "dyn.key");
  box = LLVMBuildInsertValue(builder, box, data, DATA, "dyn.data");
  return LLVMBuildInsertValue(builder, box, drop, DROP, "dyn.box");
}

static LLVMValueRef dynamic_data(LLVMBuilderRef builder, LLVMValueRef box) {
  return LLVMBuildExtractValue(builder, box, DATA, "dyn.data");
}

void dynamic_rc(LLVMBuilderRef builder, LLVMValueRef box, LLVMValueRef dup) {
  LLVMValueRef data = dynamic_data(builder, box);
  LLVMValueRef hook =
      dup ? dup : LLVMBuildExtractValue(builder, box, DROP, "dyn.drop");
  LLVMTypeRef ptr = LLVMTypeOf(data);
  LLVMTypeRef unit = LLVMVoidTypeInContext(LLVMGetTypeContext(ptr));
  LLVMTypeRef fn = LLVMFunctionType(unit, &ptr, 1, 0);
  if (dup) {
    LLVMBuildCall2(builder, fn, hook, &data, 1, "");
    return;
  }

  // Zero-filled arrays contain empty references with no destructor.
  LLVMContextRef ctx = LLVMGetTypeContext(ptr);
  LLVMValueRef parent = LLVMGetBasicBlockParent(LLVMGetInsertBlock(builder));
  LLVMBasicBlockRef live =
      LLVMAppendBasicBlockInContext(ctx, parent, "dyn.live");
  LLVMBasicBlockRef done =
      LLVMAppendBasicBlockInContext(ctx, parent, "dyn.done");
  LLVMBuildCondBr(builder, LLVMBuildIsNull(builder, hook, "dyn.empty"), done,
                  live);
  LLVMPositionBuilderAtEnd(builder, live);
  LLVMBuildCall2(builder, fn, hook, &data, 1, "");
  LLVMBuildBr(builder, done);
  LLVMPositionBuilderAtEnd(builder, done);
}

static LLVMValueRef dynamic_matches(LLVMBuilderRef builder, Type *type,
                                    LLVMValueRef box) {
  LLVMValueRef key = dynamic_id(builder, type);
  if (!key || !box) {
    return NULL;
  }
  LLVMValueRef actual = LLVMBuildExtractValue(builder, box, TYPE_ID, "dyn.key");
  return LLVMBuildICmp(builder, LLVMIntEQ, actual, key, "dyn.match");
}

// The caller must also establish unique ownership before writing.
LLVMValueRef dynamic_candidate(LLVMBuilderRef builder, Type *type,
                               LLVMValueRef box, LLVMBasicBlockRef fresh) {
  LLVMValueRef match = dynamic_matches(builder, type, box);
  if (!match) {
    return NULL;
  }
  LLVMValueRef parent = LLVMGetBasicBlockParent(LLVMGetInsertBlock(builder));
  LLVMBasicBlockRef check = LLVMAppendBasicBlockInContext(
      LLVMGetTypeContext(LLVMTypeOf(box)), parent, "dyn.check");
  LLVMBuildCondBr(builder, match, check, fresh);
  LLVMPositionBuilderAtEnd(builder, check);
  return dynamic_data(builder, box);
}

LLVMValueRef dynamic_access(LLVMBuilderRef builder, Type *type,
                            LLVMTypeRef storage, LLVMValueRef box,
                            LLVMValueRef *swap) {
  LLVMValueRef match = dynamic_matches(builder, type, box);
  if (!match || !storage || !LLVMTypeIsSized(storage)) {
    return NULL;
  }

  LLVMBasicBlockRef start = LLVMGetInsertBlock(builder);
  LLVMValueRef parent = LLVMGetBasicBlockParent(start);
  LLVMContextRef ctx = LLVMGetTypeContext(storage);
  // A mismatch may have smaller storage. Only load after checking the key.
  LLVMBasicBlockRef hit = LLVMAppendBasicBlockInContext(ctx, parent, "dyn.hit");
  LLVMBasicBlockRef end = LLVMAppendBasicBlockInContext(ctx, parent, "dyn.end");
  LLVMValueRef miss = swap ? *swap : codegen_none_typed(builder, storage);
  LLVMBuildCondBr(builder, match, hit, end);
  LLVMPositionBuilderAtEnd(builder, hit);
  LLVMValueRef data = dynamic_data(builder, box);
  LLVMValueRef value = LLVMBuildLoad2(builder, storage, data, "dyn.value");
  if (swap) {
    LLVMBuildStore(builder, *swap, data);
  } else {
    value = codegen_some(value, builder);
  }
  LLVMBuildBr(builder, end);

  LLVMPositionBuilderAtEnd(builder, end);
  LLVMValueRef result = LLVMBuildPhi(builder, LLVMTypeOf(value), "dyn.result");
  LLVMAddIncoming(result, (LLVMValueRef[]){miss, value},
                  (LLVMBasicBlockRef[]){start, hit}, 2);
  if (swap) {
    // Release the displaced value on success or the rejected input on failure.
    *swap = result;
    return match;
  }
  return result;
}
