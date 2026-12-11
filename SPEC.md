# The extension-fs Specification

## 1. Introduction

### 1.1 Overview

`extension-fs` lets Silica programs **change** the file system. It has two modules:

- **`fs`**: pure. Sends requests to the worker and decodes its replies.
- **`dangerous_fs`**: the FFI worker, over the C wrapper `silica_fs.c`.

Reading (listing folders, metadata, link targets) belongs to `extension-path`, and the two are made to be used together. "Silica §N" is the language specification (`silica spec`), and "FFI §N" its `silica_ffi_wrapper_specification.md`.

### 1.2 Design Principles

- **The caller decides.** The wrapper makes no choices about what to change.
- **Nothing is lost by accident.** Only `:rename`, `:copy_over`, `:unlink`, `:rmdir` and `:walk_remove` overwrite or remove a file's contents or name. Every other op that makes something fails with `EEXIST` when the name is taken. (`:copy_attrs`, `:chmod`, `:chown`, `:set_times` and `:touch` change attributes; `:touch` is also content with a file that is there.)
- **Whole operations in C.** A copy, and the walk's folder handles, stay on the C side, for speed and so that a path is not looked up twice.
- **Fail soft, never silent.** An operating-system error is a reply with `ok: false`.
- **Binary safe.** Paths are exact bytes.

### 1.3 Supported Compilers and Targets

Compiler 999888 or later; `macos-applesilicon`, `linux-aarch64` and `linux-x86_64`. Not for boards.

### 1.4 Installation

`silica install fs` unpacks into `./ext/fs/`, and the CLI builds the C wrapper from there. A project must not have modules of its own named `fs` or `dangerous_fs`.

## 2. Modules

| Module | Effects | Exports |
|--------|---------|---------|
| `fs` | `concurrency` inside `request`/`request2`; otherwise pure | `request/7`, `request2/8`, `decode/1`, `entry/1`, `entries/1`, `text/1`, `failed_step/1`, `decimal/1` |
| `dangerous_fs` | `external_danger`, `concurrency` | `worker/2` |

## 3. The Worker Protocol

### 3.1 Starting the Worker

Once, after `register_failure_reporter`:

```silica
_w: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_fs@worker, :dangerous_fs_worker, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
```

`fs@request` sends to the name `:dangerous_fs_worker`. The worker takes one request at a time, in order, on a thread of its own. A module that uses `dangerous_fs` must be named `dangerous_*` (FFI §3.1); one that uses only `fs` need not be.

### 3.2 Requests

```silica
fs@request(op: atom, reply_to: actor_ref, id: int64, a: int64, b: int64, c: int64, path: string) -> boolean
fs@request2(op: atom, reply_to: actor_ref, id: int64, a: int64, b: int64, c: int64, from: string, to: string) -> boolean
```

`request2` is for the ops on two paths, marked *from, to* in §3.4; `request` is for all others, with `""` for an op with no path. Using the wrong one is answered with `EINVAL`, and nothing is changed. `a`, `b` and `c` are 0 where §3.4 does not mention them.

The message itself is `(:fs_request, op, reply_to, id, a, b, c, args)`, with `args` holding the paths as `<decimal length>:<bytes>` fields.

### 3.3 Replies

The reply is `(:fs_reply, raw)`. `raw` is external-danger-touched: the handler that receives it must re-create it (`recreate(raw, { max_bytes: 1048576 })`) before anything else (FFI §7.7). Do not ask for `utf8`. Then `fs@decode` gives:

| Field | Type | Meaning |
|-------|------|---------|
| `id` | `int64` | The request's id; -1 when the reply is malformed |
| `op` | `atom` | The request's op; `:unknown` for one the worker does not know |
| `ok` | `boolean` | Whether it worked |
| `value` | `int64` | By op (§3.4) |
| `error_code` | `int64` | `errno`, 0 when ok. The numbers differ between systems |
| `error_name` | `string` | Its portable name, such as `"ENOENT"`; `""` when ok, `"OTHER"` for a rare one (§7) |
| `error_text` | `string` | Its message, such as `"No such file or directory"`; `""` when ok |
| `body` | `string` | More, for the ops in §3.4 that say so |

On the wire `raw` is these, as fields, with the op's number and a tag (0 ok, 1 error) for `op` and `ok`, in the order id, op, tag, value, error_code, error_name, error_text, followed by the body.

### 3.4 Operations

Modes are numbers: 0755 is 493. Where the umask applies, it is the process's.

**Making and naming**

| Op | Paths | Numbers | Notes |
|----|-------|---------|-------|
| `:make_dir` | path | `a` mode; `b` umask to use for this call, or -1 for the process's own | On failure, `value` is 1 when path is a folder, or a link to one, already |
| `:make_node` | path | `a` mode, `b` device number, `c` the kind's letter: 112 `p` fifo, 115 `s` socket, 99 `c`, 98 `b` | The umask applies |
| `:hard_link` | from, to | `a` 1 to follow a symbolic link `from`, 0 to link to the link itself | |
| `:symlink` | from, to | | Makes the link `to`, whose text is `from` |
| `:rename` | from, to | | Replaces `to` |
| `:rename_new` | from, to | | `EEXIST` when `to` exists. In one step where the file system can, else by looking first |

**Removing**

| Op | Paths | Notes |
|----|-------|-------|
| `:unlink` | path | Anything but a folder; a symbolic link is not followed |
| `:rmdir` | path | An empty folder; `ENOTEMPTY` for one that is not |

**Attributes**

| Op | Paths | Numbers | Notes |
|----|-------|---------|-------|
| `:chmod` | path | `a` mode; `b` which of its bits to set (4095 for all), the others being kept; `c` a sum of 1 to follow a symbolic link and 2 to do nothing when the mode is right already | `value` is the mode path then has. `ENOTSUP` when the system cannot set a link's own mode. `b` 0 with `c` 3 changes nothing and tells the mode |
| `:chown` | path | `a` user id, `b` group id, -1 to keep | A symbolic link is not followed |
| `:set_times` | path | `a` access and `b` modification time, in nanoseconds since the epoch; `c` 1 to follow a symbolic link | |
| `:touch` | path | `a` a sum of the flags below; `b` access and `c` modification time, in nanoseconds since the epoch, with flag 16 | Sets one time or both, and with flag 4 makes an empty file (mode 0666, less the umask) when there is none. A file that is there keeps its contents, and is never waited on. `value` is 1 when the file was made |
| `:writable` | path | | `value` is 1 when this user may write path (`access`), else 0. Always ok. Changes nothing |

Touch flags: 1 set the access time, 2 set the modification time, 4 make the file when there is none, 8 follow a symbolic link, 16 set to `b` and `c` instead of to now. What `touch file` does is 15. A time that is not set keeps its value, which `:set_times` can only do by being told it. Setting both times to now (1 and 2 without 16) is allowed to anyone who may write the file; every other combination only to its owner. Without flag 8, a symbolic link's own times are set. When the file could not be made, `fs@failed_step(body)` is `:create`.

**Copying**

| Op | Paths | Numbers | Notes |
|----|-------|---------|-------|
| `:copy_new` | from, to | `a` a sum of the flags below; `b` the mode to make `to` with, less the umask | Copies a file's bytes to a new file |
| `:copy_over` | from, to | `a` a sum of the flags below | Copies a file's bytes to one that is there |
| `:copy_link` | from, to | | A new symbolic link with the same text as the link `from` |
| `:copy_node` | from, to | | A new fifo, socket or device like `from`, mode 0600 |
| `:copy_attrs` | from, to | | Owner, extended attributes, ACL, mode and times. An owner or extended attribute that cannot be kept is let go (and with the owner, the set-user-ID and set-group-ID bits); a mode or time that cannot is an error. A symbolic link's own are copied. Never waits on a fifo |

Copy flags: 2 empty `to` first (`:copy_over`), 4 copy no bytes, 8 leave holes for blocks of zeros, 16 take only a regular file and not through a symbolic link (else `EINVAL` or `ELOOP`; without this flag, copying from a fifo waits for a writer). `value` is the number of bytes copied. When a copy fails, `fs@failed_step(body)` says where: `:open` (the source), `:create` (opening the target), `:read` or `:write`; a partial target is left for the caller.

**The walk**, for going through a folder tree safely. The worker keeps a stack of open folders. Each walk op looks `path` up in the innermost, or in the working directory when none is open. Names below it are never reached through a path, so swapping a folder for a symbolic link in the middle of a walk cannot lead it astray.

| Op | Path | Numbers | Notes |
|----|------|---------|-------|
| `:walk_start` | | | Raises the limit on open files as far as it goes, to 10240. `fs@text(body)` is the identity of `/`. Optional; it does not end a walk that is under way |
| `:walk_stat` | path | `a` 1 to fill in `locked` | `fs@entry(body)` (§3.5). Never follows a link |
| `:walk_enter` | path | | Opens a folder and reads its names. Fails for a symbolic link. `value` is 1 when it has names, 0 when empty; `fs@text(body)` is its identity. **Compare it** with the identity `:walk_stat` or `:walk_batch` gave, to know that the folder is the one that was looked at |
| `:walk_batch` | | `a` as for `:walk_stat` | `fs@entries(body)`: the innermost folder's next entries, `value` of them, at most 64; 0 at the end |
| `:walk_leave` | | | Closes the innermost folder. `value` is how many are still open. `EINVAL` when none is |
| `:walk_remove` | path | `a` 1 to remove it as an empty folder, else as anything but a folder | Never follows a link |
| `:walk_end` | | | Closes all of them |

**The walk is where the reply says it is.** A `:walk_enter` whose reply is not `ok` has not entered the folder, a `:walk_leave` whose reply is not `ok` has not left one, and a `:walk_batch` whose reply is not `ok` has used up no names. That holds when memory runs out too, when the reply may be `ENOMEM`, or malformed (`id` -1). The same goes for every other op: one that answers so for want of memory for its reply has done nothing. (A copy that ran out of memory for its buffer has made its target, as `:read` in §3.4 says.)

If `recreate` rejects a reply as larger than your `max_bytes`, the op was still carried out. A batch is 64 entries, so 1048576 is enough for names of up to 1 KB or so each; file systems stop at 255 bytes.

### 3.5 Entries

| Field | Type | Meaning |
|-------|------|---------|
| `name` | `string` | |
| `kind` | `atom` | `:file :dir :symlink :fifo :socket :char_device :block_device :unknown`, or `:error` when it could not be looked at |
| `is_empty` | `boolean` | Its size is 0 |
| `dev` | `int64` | Its device |
| `identity` | `string` | `"<device>:<inode>"`: the same for two names of one file only |
| `locked` | `boolean` | With `a` 1: this user may not write it. Always false for a symbolic link |
| `error_name`, `error_text` | `string` | For `:error`, why |

## 4. Functions of `fs`

| Function | Result |
|----------|--------|
| `request/7`, `request2/8` | §3.2. `true` when the request was queued |
| `decode(text: string)` | The reply (§3.3). Never fails: see `id` |
| `entry(body: string)` | The entry of a `:walk_stat` reply; kind `:unknown` and name `""` when malformed |
| `entries(body: string)` | `List[<entry>, mem(normal)]`, of a `:walk_batch` reply, in the folder's order |
| `text(body: string) -> string` | A body's first field: an identity |
| `failed_step(body: string) -> atom` | Of a failed copy or `:touch`: `:open :create :read :write`, or `:none` (§3.4) |
| `decimal(n: int64) -> string` | n in decimal |

The reply's type, written out (Silica has no type aliases):

```silica
{ id: int64, op: atom, ok: boolean, value: int64, error_code: int64, error_name: string, error_text: string, body: string }
```

and an entry's:

```silica
{ name: string, kind: atom, is_empty: boolean, dev: int64, identity: string, locked: boolean, error_name: string, error_text: string }
```

## 5. Limits

- The umask belongs to the whole process, and `:make_dir` with `b` of 0 or more changes it for an instant. Do not have another FFI worker make files, or read the umask, at that instant: wait for the reply first.
- `:rename_new`, on a file system without an exclusive rename, can lose a race with another program.
- A walk has one open file per level, so it can go about 10,000 levels deep.
- There is one walk per worker. `dangerous_fs@worker` may be spawned again under another name, but `fs@request` only sends to `:dangerous_fs_worker`.

## 6. Example

[`examples/tour`](examples/tour/dangerous_tour.silica) in the repository.

## 7. Errors

Names `error_name` may have: `EPERM ENOENT EINTR EIO ENXIO EBADF EAGAIN ENOMEM EACCES EFAULT EBUSY EEXIST EXDEV ENODEV ENOTDIR EISDIR EINVAL ENFILE EMFILE ENOTTY ETXTBSY EFBIG ENOSPC ESPIPE EROFS EMLINK EPIPE ENAMETOOLONG ENOTEMPTY ELOOP EDQUOT ESTALE EOVERFLOW ENOSYS ENOTSUP`, and `OTHER`.

| Condition | Reply |
|-----------|-------|
| Unknown op | `ENOSYS`, `op` `:unknown` |
| A path with a NUL byte, or the wrong number of paths | `EINVAL` |
| No memory, even for an error reply | An empty `raw`: the next row |
| Not a reply | `decode` gives `id` -1, `error_name` `"OTHER"` |

## 8. Anti-Patterns

| Must not | Instead |
|----------|---------|
| Use `raw` before `recreate` | Re-create it in the handler that receives it (§3.3) |
| Compare `error_code` with a number | Compare `error_name` |
| Remove a tree with `:unlink` and joined paths | Use the walk (§3.4) |
| Delete a source after a copy without reading `ok` | Check `ok` first; a full disk may show only at the end |
| Ask `:make_dir` and look at `error_name` alone for `mkdir -p` | `value` is 1 when the folder is there, whatever the error |

## 9. Versions

| Version | Change |
|---------|--------|
| 0.1.0 | First release |
| 0.2.0 | `:touch` |
