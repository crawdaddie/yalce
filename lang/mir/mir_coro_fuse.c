#include "mir.h"

static MirFunction *coro_target(MirFunction *fn, MirInstr *instr) {
  if (!instr || instr->kind != MIR_CORO_NEW) {
    return NULL;
  }
  if (instr->data.call.specialized_fn) {
    return instr->data.call.specialized_fn;
  }

  MirInstr *callee =
      mir_function_find_def_instr(fn, instr->data.call.callee);
  return callee && callee->kind == MIR_FN_REF ? callee->data.fn_ref.fn : NULL;
}

static size_t coro_source_count(MirCoroOp op) {
  switch (op) {
  case MIR_CORO_OP_MAP:
  case MIR_CORO_OP_MAP_OPT:
  case MIR_CORO_OP_LOOP:
  case MIR_CORO_OP_REPEAT:
    return 1;
  case MIR_CORO_OP_ZIP:
    return 2;
  default:
    return 0;
  }
}

static void dump_coro_new(FILE *stream, MirInstr *instr, MirFunction *target) {
  fprintf(stream, "#   %%%u = coro.new $%s(", instr->result, target->name);
  for (size_t i = 0; i < instr->data.call.operands.len; i++) {
    fprintf(stream, "%s%%%u", i ? ", " : "", instr->data.call.operands.items[i]);
  }
  fputs(")\n", stream);
}

void mir_coro_fusion(MirProgram *program, FILE *stream) {
  if (!program || !stream || mir_program_had_error(program)) {
    return;
  }

  // Report connected constructors before ownership passes obscure the input.
  for (size_t f = 0; f < program->functions.len; f++) {
    MirFunction *fn = program->functions.items[f];
    for (size_t b = 0; b < fn->blocks.len; b++) {
      MirBlock *block = fn->blocks.items[b];
      for (size_t i = 0; i < block->instrs.len; i++) {
        MirInstr *consumer = &block->instrs.items[i];
        MirFunction *target = coro_target(fn, consumer);
        if (!target) {
          continue;
        }

        MirCoroOp op = target->metadata.coro_op;
        const size_t first_source =
            op == MIR_CORO_OP_MAP || op == MIR_CORO_OP_MAP_OPT ||
                    op == MIR_CORO_OP_REPEAT
                ? 1
                : 0;
        size_t source_count = coro_source_count(op);
        for (size_t s = 0; s < source_count; s++) {
          size_t slot = first_source + s;
          if (slot >= consumer->data.call.operands.len) {
            continue;
          }
          MirValueId source = consumer->data.call.operands.items[slot];

          // shortcut: same-block edges only; expand with dominance analysis.
          for (size_t p = 0; p < i; p++) {
            MirInstr *producer = &block->instrs.items[p];
            if (producer->result != source) {
              continue;
            }
            MirFunction *upstream = coro_target(fn, producer);
            if (!upstream) {
              break;
            }

            fprintf(stream,
                    "# coro fusion candidate in %s bb%u: %%%u (%s) -> "
                    "%%%u (%s), source operand %zu; eligibility unchecked\n",
                    fn->name, block->id, producer->result, upstream->name,
                    consumer->result, target->name, slot);
            dump_coro_new(stream, producer, upstream);
            dump_coro_new(stream, consumer, target);
            // Prefix headers so diagnostics cannot shadow the normal MIR dump.
            fputs("# producer body (before ownership passes)\n# ", stream);
            dump_function(stream, upstream);
            fputs("# consumer body (before ownership passes)\n# ", stream);
            dump_function(stream, target);
            break;
          }
        }
      }
    }
  }
}
