# Name and path limits

How to build the driver for names longer than the stock firmware's, and what that costs.

**Never return a volume containing extended names to Siemens firmware.**
The normal limit is 126 UTF-16 units per component. EL71 v45 can stop in
[stock journal replay](stock-journal.md#6-fatal-and-stuck-paths) on a
record larger than 0x11C bytes (the check at A0565080). A 256-unit name produces a
540-byte (0x21C) object header. Use a separate private volume for the
Symbian profile. Rebuilding the driver with stock limits does not convert
existing data.

## Building

The default build keeps the stock limits. To build the optional profile
and its host image tool, run the following from the repository root.

```sh
make SIEFFS_NAME_MAX=256 SIEFFS_PATH_MAX=1024 lib/libsieffs.a img
```

For a build system using CPPFLAGS, the equivalent command is

```sh
make CPPFLAGS='-DSIEFFS_NAME_MAX=256 -DSIEFFS_PATH_MAX=1024' lib/libsieffs.a img
```

Use either method. Each definition is independent. The Makefile tracks
compiler flags, including a return to the default configuration with
`make lib/libsieffs.a img`. Use a separate output tree for concurrent
builds with different options.

**Compile all callers and the library with identical definitions.**
Changing the name limit changes the ABI of `sieffs_file_t`, `sieffs_stat_t`
and `sieffs_dirent_t`. Rebuild any separately compiled callers too.
For example, compile a C17 application source with

```sh
cc -std=c17 -Iinclude -DSIEFFS_NAME_MAX=256 -DSIEFFS_PATH_MAX=1024 -c app.c
cc app.o lib/libsieffs.a -o app
```

| Definition | Default | Supported range | Unit |
| --- | ---: | ---: | --- |
| SIEFFS_NAME_MAX | 126 | 1–256 | UTF-16 code units per component |
| SIEFFS_PATH_MAX | 512 | 3–1024 | UTF-8 bytes including separators and final NUL |

An astral character takes two UTF-16 units. The 1024-byte profile accepts
up to 1023 UTF-8 bytes before the NUL. In both profiles a path goes through at
most 64 directories. Choose a path limit large enough for the encoded components.
Paths are supplied by the caller and have no length field on flash.

## Storage and interoperability

ELKA and SGOLD2 use the same [object header](stock-ffs.md) in both profiles. The little-endian
16-bit count at byte 26 precedes the UTF-16 units at byte 28. There is no new volume marker. During
the initial scan, a build that finds a live object header above its configured name limit returns
`SIEFFS_ERR_NAMETOOLONG` before repair, including on a read-only request. The failed mount cannot
format the volume. Use a compatible driver to recover it. A path too long for the caller's build is
rejected at lookup.

On ELKA a 242-unit header fits inline in 512 bytes. At 243 units the
header moves to a single-program region. Adding the first part to an
existing file then replaces the header through the normal copy-on-write
path. The data-space reserve covers two maximum headers, four parts
and one copy of a directory record for unlink. Raising the name limit
from 126 to 256 increases it from 2016 to 2912 bytes on ELKA and from
976 to 1496 bytes on SGOLD2.

SGOLD keeps its own limit in every build: a name is at most 128 encoded bytes,
the UTF-8 marker included. A smaller SIEFFS_NAME_MAX may reject a component
during enumeration or lookup.

## Memory

Sizes in bytes for ARM926EJ-S in ARM state, GCC 14.2.1 at -Os. Run `make bench-arm`
and `make SIEFFS_NAME_MAX=256 SIEFFS_PATH_MAX=1024 bench-arm` for the local
toolchain. Stack frames exclude callees and interrupts.

| Allocation | Default | Extended |
| --- | ---: | ---: |
| Volume | 7080 | 7080 |
| Scratch per volume | 8192 | 8192 |
| Open file | 392 | 652 |
| Directory iterator | 300 | 300 |
| File status | 520 | 1040 |
| Directory entry | 516 | 1036 |
| Internal header in memory | 276 | 536 |
| Rename stack frame | 1144 | 1920 |
| Rename replay stack frame | 1192 | 1984 |
| Object check stack frame | 1024 | 1544 |
| Mount stack frame | 680 | 936 |

Frames add up along a call chain: a mount runs the object check, which walks
the tree. Check the complete chain on the target before sizing task stacks.

## Tests

`make test-limits` builds three independent sanitizer-enabled programs.
It checks component and path boundaries, file growth after reopening,
directory growth, garbage collection and attempts to mount volumes
with different limits. The test uses disposable simulated NOR.
