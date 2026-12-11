# extension-fs

> [!IMPORTANT]
> **Cryptography: what this extension uses, and where**
>
> - **[Cryptography](contract/cryptography.md)**: every algorithm, protocol, key and certificate.
> - **[Cryptographic bill of materials (CBOM)](contract/cbom.cdx.json)**: the same facts in machine-readable form (CycloneDX 1.6).

Changing the file system from Silica, as an extension a project adds with `silica install fs`:
make, touch, copy, rename, link and remove files and folders, set their modes, owners and times, and
walk a folder tree to remove it without ever following a symbolic link out of it.

- **`fs`**: pure Silica. Builds requests and decodes replies.
- **`dangerous_fs`**: the FFI worker that carries the requests out.

It only changes things. To read the file system (list a folder, look at a file's metadata), use
[`extension-path`](https://github.com/Silica-Language-and-Compiler/extension-path) beside it.

Silica has no built-in for any of this yet, so it goes through a C wrapper
(`src/dangerous_exposure_source/fs/silica_fs.c`) run by an FFI worker actor. What to change is
decided in Silica; the wrapper overwrites or removes a file only in the operations whose job
that is. [`SPEC.md`](SPEC.md) has every operation and function.

## Use it

```bash
silica install fs                       # into ./ext/fs/, C wrapper included
```

Spawn the worker once, ask with `fs@request`, and re-create each `(:fs_reply, raw)` in the handler
that receives it before decoding it with `fs@decode`. [`examples/tour`](examples/tour) is a
complete program.

## Develop

```bash
silica test src                  # fs_test (pure), dangerous_fs_test (a real worker, in a new folder in /tmp)
tools/memory_test.sh             # the C wrapper when memory runs out
tools/package.sh                 # dist/fs.zip, as the release builds it
python3 -I tools/check_cbom.py   # the CBOM is well formed and agrees with the source

cd examples/tour                 # try the zip the way a user would
silica install ../../dist/fs.zip
silica run .                     # exits 2 (:ok)
```

The compiler prints warning W4001 for each FFI binding; that is expected.

## Release

Every merge into `main` is released by the [Build and release](.github/workflows/release.yml)
workflow as `vX.Y.Z`, with `fs.zip` and `SPEC.md`. `main` only accepts pull requests, and the
workflow lints and tests each one on every platform. A release bumps the patch number of the
newest tag; for a new minor or major version, raise `version` in `silica.bom`.

## License

Apache License 2.0. See [LICENSE](LICENSE).
