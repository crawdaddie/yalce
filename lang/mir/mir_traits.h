#ifndef _LANG_MIR_TRAITS_H
#define _LANG_MIR_TRAITS_H

#include "mir.h"

MirValueId mir_trait_impl(MirBuilder *builder, Ast *ast, MirCtx *ctx);
MirValueId mir_from_value(MirBuilder *builder, Ast *origin, MirValueId value,
                          Type *source, Type *target);

#endif
