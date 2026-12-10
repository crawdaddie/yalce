# Editable persistence

The runtime exposes named, mmap-backed files for primitive buffers and
serialized blobs:

```ylc
let open = extern fn Ptr -> Int -> Int -> Ptr;
let data = extern fn Ptr -> Ptr;
let flush = extern fn Ptr -> Int;
let close = extern fn Ptr -> Int;
```

`open` takes a path, a type, and a byte count. Use the constants `1` for
bytes, `2` for `I32`, `3` for `F64`, and `4` for a serialized blob. The returned
handle is opaque; `data` returns the writable payload pointer. Call `flush`
before handing data to another process. Both return `0` on success; `close`
also unmaps and releases the handle.

Each file has a versioned header containing magic, version, type, payload size,
and header size. Existing files must match all requested values; malformed,
truncated, or mismatched files are rejected. Files are created with mode 0600.

This stores bytes, not YLC object graphs. Pointers, reference-count metadata,
closures, and allocator state must be serialized explicitly and must not be
placed in the mapped payload.
