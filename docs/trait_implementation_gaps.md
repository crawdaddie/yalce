# Trait implementation gaps

The compiler can carry and check trait predicates, but implementation validation,
instance inference, and MIR dispatch remain incomplete. Generic `iter` needs
instance inference and specialization support before user-defined iterable
implementations can work reliably.

## Existing foundation

- `TypeClass` stores a name, parameters, implementation module, and rank.
  Instances live on `Type.implements`.
- `Predicate` supports trait membership, comparison witnesses, and field/index
  requirements.
- Generalization preserves generic obligations; instantiation freshens them;
  substitution updates them; resolution defers unresolved generic obligations.
- Coroutine types receive `From<List<T>>` and `From<Array<T>>` instances.
- Tests cover predicate freshening, deferral, and concrete conversions.

Sources: [type.h](../lang/types/type.h), [inference.c](../lang/types/inference.c),
[infer_let.c](../lang/types/infer_let.c), [type.c](../lang/types/type.c),
[test_inference.c](../test/test_inference.c).

## Missing pieces

### Trait contracts and implementation validation

The parser accepts `let Synth : Arithmetic = module ...` as `AST_TRAIT_IMPL`.
`type_trait_impl` looks up the trait template but does not validate the
implementation against it. It checks that the target type exists, then attaches
the inferred implementation.

Missing checks include whether the trait exists, required methods are present,
and method signatures agree with the contract. The `IMPLEMENTS` parser token
has no grammar production.

Sources: [parser.y](../lang/parser.y), [trait.c](../lang/types/trait.c).

### Instance inference

`get_typeclass_instance` matches trait names and equal parameter lists.
The trait branch of `resolve_predicates` defers when the target or any parameter
is generic. It does not match an instance pattern and unify its parameters to
learn unknown types.

For example, resolving an iterator over `Array<Int>` must establish that its
yield type is `Int`. Simply deferring `Coroutine<T> : From<Array<Int>>` cannot
establish that relationship.

A general solution needs instance matching that produces substitutions, retries
affected obligations, and diagnoses ambiguity. The policy for overlapping
instances also needs definition; duplicate instances are currently ignored.

Sources: [inference.c](../lang/types/inference.c), [type.c](../lang/types/type.c).

### Consistent instance visibility

Registration mutates the target type's instance list. Code intended to propagate
instances to existing type occurrences is disabled with `#if 0`.

Visibility across previously copied types needs regression coverage and a defined
policy. Do not assume that attaching an instance updates every existing type
occurrence.

Source: [trait.c](../lang/types/trait.c).

### Strict obligation checking

The trait resolver exempts `Eq` and pointer types from ordinary missing-instance
failure. These exceptions mean successful resolution does not always prove that
an implementation exists.

Their intended semantics need definition before resolved predicates can serve as
reliable evidence for method selection.

Source: [inference.c](../lang/types/inference.c).

### MIR method dispatch

The older AST backend has special handling for `Constructor`, `Arithmetic`, and
`From`. MIR's expression switch has no `AST_TRAIT_IMPL` case. Predicate checking
alone does not select and emit implementation methods in MIR.

User-defined traits need implementation registration in the MIR path and concrete
method selection during specialization. Generic calls must retain enough
information for that selection and fail explicitly if no implementation exists.

Sources: [codegen.c](../lang/backend_llvm/codegen.c), [mir.c](../lang/mir/mir.c).

## Implications for iter

Currently `make_iter_env` reuses the type of `cor_loop`:

```text
iter : Coroutine<T> -> Coroutine<T>
```

Application inference admits lists and arrays through `From`, while the MIR
intrinsic directly chooses list/array iterator wrappers. In a generic helper,
the declared input can therefore become a coroutine too early, conflicting with
specialization at an actual array input.

A proposed signature preserves the iterable input:

```text
iter : C -> Coroutine<T>
where Coroutine<T> : From<C>
```

Reusing `From` avoids introducing another trait for the initial list/array fix.
It still requires inferring `T` from `C`, retaining the obligation through generic
helpers, and selecting the iterator wrapper after specialization. Changing only
the builtin signature is insufficient. User-defined iterables additionally need
validated implementations and MIR dispatch.

Sources: [builtins.c](../lang/types/builtins.c),
[infer_application.c](../lang/types/infer_application.c),
[mir_core.c](../lang/mir/mir_core.c).

## Suggested order and regression coverage

1. Add a failing generic-helper test used with both lists and arrays. Check input
   types, yield types, emitted MIR definitions, and runtime results.
2. Implement the necessary instance inference and iterator specialization; reject
   unsupported inputs rather than leaving unresolved calls.
3. Validate implementation contracts. Test unknown traits, missing methods, wrong
   signatures, and duplicate implementations.
4. Define instance visibility and ambiguity rules. Test registration before and
   after existing type occurrences.
5. Add MIR dispatch with a user-defined iterable test, including a generic helper
   calling its implementation.

Coroutine fusion remains paused and is independent of these repairs.
