# Typed MIR codec, version 2

`lang/mir/mir_codec.h` encodes a borrowed `MirUnit` and decodes an isolated,
owned `MirDecoded`. It does not read files, find imports, submit native objects
or execute initializers. The optional [module loader](module_loader.md) now uses it
at import resolution.

## API and ownership

- `mir_codec_encode(unit, &bytes, &length)` returns malloc-owned bytes.
  Keep the extraction view and its source arenas alive through encoding.
- `mir_codec_decode(bytes, length, &decoded)` validates before returning a
  result. Every failure leaves `decoded == NULL`. Input bytes may then be freed.
- `mir_codec_view(decoded)` exposes owned exports, schemes and definitions.
- `mir_codec_program(decoded)` exposes an isolated hydrated program. Module 0
  owns the decoded definitions; native extern descriptors follow local functions.
  Exports and the initializer are in `program->modules.items[0]`.
- `mir_codec_global_ref(decoded, op, &ref)` resolves a qualified global name to
  module identity and export name. It also works on copied instructions.
- `mir_codec_free(decoded)` destroys the owned MIR/type/string arena. Keep it
  alive while its exports, functions or later specializations remain referenced.

Core builtins are rebound against the receiving process's registry. Registered
extension providers rebind their handlers by name and schema version. Extern
references retain names and signatures; address resolution belongs to linking.
Decoding allocates fresh inference variable IDs, consistently across distinct
nodes representing the same variable. Failed decoding may consume IDs but
publishes no symbols. Registry types/handlers are receiving-process state.

The hydrated program uses local IDs and generation 0. The graph loader seeds this
graph before caller IDs are allocated and stamps the destination generation.
Set the caller's `build_module` before requesting specializations. Ownership is
not inferred from function names.
`mir_codec_decode_into(bytes, length, imports, &out)` resolves foreign
function/template/module references against a borrowed destination prefix.
The new arena owns appended functions/modules; failed decoding leaves the prefix
unchanged. Definition and materialization owners retain distinct destination IDs.
Standalone execution decoding still rejects missing dependencies.

Global operations have slot -1 and a qualified logical name. Neither caller
slots nor runtime addresses appear in the bytes. This establishes symbolic
identity. The optional [native adapter](module_abi.md) now maps it to versioned
module-owned storage; the default source pipeline remains unchanged.

## Wire format

All integers use little endian. Booleans and enum tags are unsigned 32-bit
values. Signed 32-bit fields use their two's-complement representation. Float
and double constants use their IEEE binary bits; no C struct layouts are stored.

The header is the four bytes `YMIR`, followed by unsigned 32-bit version `2`.
This version pins the field order, MIR/type enum meanings and core builtin
semantics. Changes to those contracts require a version bump. Compiler, target
and plugin fingerprints belong in the artifact loader.

Limits: 64 MiB input/output, 64 MiB accounted graph allocation, 100,000 items
per vector/graph, 1,024 graph nesting levels, and 100,000 structural type-validation
steps. MIR function/registry scaffolding adds bounded arena overhead. Lengths
are checked before allocation; trailing bytes are rejected.

Identifiers are a 32-bit byte count including the terminating NUL, followed by
those bytes. Count zero means absent. Embedded NUL is rejected. String constants
instead use a byte count and raw bytes, preserving embedded NUL.

A graph reference is a 32-bit ID. Zero means absent. IDs start at 1. Previously
seen IDs reference existing nodes of the expected kind. The next unused ID is
followed by its node tag and fields. Nodes are allocated before their edges are
read, preserving sharing and recursive declarations. Skipped/forward IDs and
kind mismatches are invalid.

| Node tag | Fields |
| --- | --- |
| 1: Type | kind, alias, traits, closure layout, coroutine/recursive flags, scope, yield boundary, attributes, kind-specific payload |
| 2: TypeList | type, next |
| 3: TypeClass | name, rank, module, parameters, next |
| 4: Predicate | kind, trait, next, kind-specific payload |
| 5: TypeEnv | name, type, quantified variables, predicates, next, generalization boundary, binding metadata, reference count, inference flags |

Type payloads retain function arguments/results/attributes, constructor names,
arguments and field names, local variable identity and metadata, recursive
reference declarations, module environments and module parameter metadata.
Comparable predicates carry an explicit argument count, restored as a
NULL-terminated vector. Unknown constructors or opaque metadata are unsupported.
Registered Int/Double/Uint64 constructors are identified by their primitive kind
and rebound from the receiving registry; unknown constructor pointers remain
unsupported. No constructor address is stored. Named recursive declarations are legal; structural cycles such as a function
returning its own type node are rejected before compiler walkers run.

The unit record contains, in order:

1. Identity, custom operator names, local initializer ID, function count and functions.
2. Export count and sorted exports: namespace, name, symbolic target, type and scheme;
   extension exports also carry their provider, schema version and payload.
3. Global count and declarations: name and type.
4. Dependency count and symbolic references.

A symbolic reference contains kind, optional module/name, and local index.
Function records contain local ID, definition and template identities, then the
signature, specialization type, semantic function metadata, ownership summary,
parameters, values and blocks. Function shells precede body decoding, allowing
mutually recursive references. Blocks retain IDs, names, instructions and
terminators. Instruction payloads explicitly encode constants, operations,
operands, phi inputs, extraction/construction layouts, closure implementations,
function references and calls. Calls retain builtin names and provider versions, callee signatures,
specialization references and operand ownership. Global operations substitute
symbolic references for process slots. See `mir_codec.c` for exact field order.

Extension payloads contain bounded vectors of 32-bit words, strings and symbolic
function references. Core validates graph references; the registered provider
validates its own schema before publishing a custom export. Handler pointers and
plugin-private C structs never enter the wire format.

Inline namespaces share their file's bundle and native object. Export records
carry local namespace paths; decoding restores namespace tables before binding
their members. Function indices span the owning file, and nested globals use
qualified names. Imported namespace aliases retain the original file's storage.
The source compiler's ownership model remains unchanged.

ASTs, source locations, arena pointers, generations, registry handlers, runtime
addresses and analysis caches are omitted. AST-backed exports, unknown extension
providers and generic module expressions remain unsupported. Plugin loading and
dependency validation belong to the module loader, before execution decoding.

## Evidence and remaining boundary

`make test_mir_codec` writes real Math in one process and decodes it in fresh
processes whose working directory has no Math source. It verifies LLVM and runs
the decoded initializer followed by a generated `$top` caller through MCJIT:

- Double clamp and PI, arithmetic with generic intermediate results;
- Double array shuffle, integer recursion and a counted native callback;
- Fresh variable IDs, quantified sharing, recursive declarations, closure layout
  and embedded-NUL strings;
- Every truncated prefix of a small graph; invalid versions, tags, graph/function/
  value/block references, structural cycles and unknown builtin names;
- Identical Math bytes with different preceding caller globals.

The producer imports Math without consuming its generic exports. Module
substitution previously mutated shared imported predicates after a caller used them:
encoding Math after Int clamp could retain Int-specific obligations and reject a
later Double caller. Substitution now copies module member entries. The loader
still snapshots canonical interfaces before caller inference; the remaining
consumers have not been established as immutable.

This codec test executes one initializer explicitly. Separate
[native ABI tests](module_abi.md) now cover relocatable storage, object reuse and
an explicit initializer registry. The graph loader now supplies import integration and independent artifact hits.
Foreign hydration supports the MathHelpers → Math gate. Audio extension coverage
and remaining limits are tracked in [the audio cache plan](audio_module_cache_plan.md).
AST-backed exports and broader module semantics remain subsequent work.
