# GlowLang 1.16.9

## New

**Files as buffers.** `fs.mmap_buffer(path, dtype)` opens a file of numbers
as a buffer without reading it first. Only the parts a program uses are read
from the disk and take up memory:

```glow
fs.write("weights.bin", buffer.from_list([0.5, 1.5, 2.5], "float32"))
let weights = fs.mmap_buffer("weights.bin", "float32")
show len(weights), weights[0]       # 3 0.5
```

Opening a 1 GB file that was already in the system's file cache took about
10 microseconds on Linux; reading the same file with `fs.read` took 0.9 to
1.4 seconds. A write such as `weights[0] = 1` changes only the buffer, never
the file.

**Saving buffers.** `fs.write(path, b)` and `fs.append(path, b)` store a
buffer's bytes. The type is not stored in the file.

A file that a buffer of the program uses is not emptied when `fs.write` or
`fs.copy` writes there: a new file takes its place, and the buffer keeps its
numbers. Another program must not shorten such a file. Windows refuses that;
on Linux and macOS the GlowLang program crashes when it reads the missing
part. See [Buffers](language_reference.md#buffers-buffer).

## Fixes

**Starting many threads at once could crash the program.** A burst of
`spawn` could start more threads than the garbage collector had room to keep
track of (128), and it then freed values that a thread left out was still
using. The collector now keeps track of every thread. More than 128 at the
same time, the main one included, raise "too many threads", which the
program can catch.

**On Windows, seven `fs` functions failed on some paths.** `fs.exists`,
`size`, `stat`, `list`, `readdir`, `mkdir` and `remove` did not work when a
folder or file name had a letter such as `é`, in a user name for example.
`fs.exists` also said that a file of 2 GB or more was missing, and `fs.size`
gave 0 for it. They now take any name and size, as the other `fs` functions
do. A script in a folder whose name
the system's code page lacks (`日本` on an English Windows) still does not
start.

**`fs.copy` onto the same file emptied it.** It now raises an error and
leaves the file as it is, also when the target is a link to the file. 1.16.7
and 1.16.8 have this fault; older releases were not checked.

## Not measured

The speed of `fs.mmap_buffer` on Windows and macOS, and with a file that is
not in the system's file cache.
