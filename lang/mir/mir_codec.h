#ifndef YLC_MIR_CODEC_H
#define YLC_MIR_CODEC_H

#include "mir_unit.h"

typedef struct MirDecoded MirDecoded;

// Bytes are malloc-owned. Decoding publishes nothing on failure.
MirUnitStatus mir_codec_encode(const MirUnit *unit, unsigned char **bytes,
                               size_t *length);
MirUnitStatus mir_codec_decode(const unsigned char *bytes, size_t length,
                               MirDecoded **out);
// Dependencies remain borrowed; the new unit owns only its appended graph.
MirUnitStatus mir_codec_decode_into(const unsigned char *bytes, size_t length,
                                    const MirProgram *imports, MirDecoded **out);
// Read the unit without resolving foreign symbols or publishing exports.
MirUnitStatus mir_codec_inspect(const unsigned char *bytes, size_t length,
                                MirDecoded **out);
void mir_codec_free(MirDecoded *decoded);
const MirUnitView *mir_codec_view(const MirDecoded *decoded);
// The decoded unit owns the hydrated program. Inspection returns NULL here.
MirProgram *mir_codec_program(MirDecoded *decoded);
MirUnitStatus mir_codec_global_ref(const MirDecoded *decoded, const MirOp *op,
                                   MirUnitRef *out);

#endif
