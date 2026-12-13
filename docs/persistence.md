# Editable persistence

The runtime exposes named, mmap-backed files for primitive buffers and
serialized blobs:

```ylc
let open = extern fn Ptr -> Int -> Int -> Ptr;
let data = extern fn Ptr -> Ptr;
let flush = extern fn Ptr -> Int;
let save_blob = extern fn () -> ();
let close = extern fn Ptr -> Int;
```

Open one global blob, then resolve named array chunks from it:

```ylc
let blob = ylc_persist_blob_open (cstr "state.blob");
let state = ylc_persist_blob_array blob "state" [|0., 1., 2., 3.|];
save_blob ();
```

`ylc_persist_blob_array blob "M.x" defaults` returns the existing chunk when
present. It copies `defaults` only when that key is new. A changed array length
creates a replacement chunk and preserves the overlapping prefix. Chunks not
looked up during a blob session are removed by `save_blob`, so the compiler can
reconcile deleted bindings. Chunk names can be compiler-derived from lexical
bindings (`M.x`); the runtime accepts the resulting key.

The compiler-aware `persist` intrinsic uses the active blob:

```ylc
let drum_filter_values = [|0.65, 0.45, 0.7, 0.75|] |> persist;
```

It derives the key from the source file and call location, and the element
size from the array's static element type. Moving the call changes its key.
Use `persist_named` for a stable explicit key:

```ylc
let matrix = persist_named "matrix" [|0.75, 0.25|];
```

The key is an ordinary YLC `String`. `persist_named key data` otherwise has
the same flat-array restrictions as `persist`.

`open` takes a path, a type, and a byte count. Use the constants `1` for
bytes, `2` for `I32`, `3` for `F64`, and `4` for a serialized blob. Array files
use type `5`. The returned
handle is opaque; `data` returns the writable payload pointer. Call `flush`
or `save_blob` after editing and before handing data to another process. Both
return `0` on success; `close`
also unmaps and releases the handle.

Each file has a versioned 24-byte header containing magic, version, type,
payload size, and header size. Existing files must match all requested values; malformed,
truncated, or mismatched files are rejected. Files are created with mode 0600.

For a flat YLC array, use `ylc_persist_array_open(path, count, element_size)`
and `ylc_persist_array_data(handle)`. The returned C struct has the ordinary
YLC array ABI (`size`, `offset`, `data`), so it can be declared in YLC as
`extern fn Ptr -> Array of T` for any chosen element type. The byte stride is
caller-supplied and must match that type.

This stores flat values, not YLC object graphs. Pointers, reference-count
metadata, closures, and allocator state must be serialized explicitly and must
not be placed in the mapped payload.
