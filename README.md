# Portable QMAC and QLINK

Run `make` to build both C executables. The assembler is derived from
xtc68's QMAC frontend and its Sozobon 68000 encoder. Source files retain
their original notices. The tools build without an xtc68 source tree.

The GST QMAC 68000 executable identifies itself as version 1.01. Its
option and directive tables were checked against the GST QMAC manual.
The GST examples exercise macro expansion, `.OTYPE`, explicit
PC-relative branch operands, and cross-module linkage.

```sh
make
./qmac first
./qmac second.asm -NOLIST -BIN second.rel
./qlink -o linked.bin first_REL second.rel
```

## QMAC command line

Use `qmac source [listing [binary]] [options]`. A source name such as
`first` resolves to `first_ASM`. Host `.asm` files are also accepted.
By default QMAC creates a full listing with symbols in `first_LIST`
and a relocatable SROFF object in `first_REL`.

Options are case-insensitive.

- `-LIST [file]` selects a full listing. `-ERRORS [file]` selects an
  errors-only listing and disables symbols. `-NOLIST` suppresses the listing.
- `-BIN [file]` enables binary output. `-NOBIN` suppresses it.
- `-SYM` and `-NOSYM` control the symbol table.
- `-NOLINK` writes a flat executable image and defaults to `first_BIN`.

Later conflicting switches win. Explicit filenames after options override
positional output names. With no arguments, QMAC prompts for commands
until it receives a blank line. The QDOS listing device names `SER1`,
`SER2`, and `CON_` send the listing to standard output on the host.
Listings use a portable text layout with addresses, bytes, and symbols.
An `R` marks a field the linker will resolve.

The portable multi-module interface remains available with `--qmac` or
the portable output options `-o`, `--sroff`, `--section`, and `--size`.
In this interface every positional path is a source module and listings
are optional. Use `-I directory` to add a host include search path in
either interface.

For inputs, both tools match dots and underscores interchangeably in
the filename, including `example_ASM` and `example.asm`. An exact
filename wins. Matching then ignores case and tries separator aliases.
Ambiguous matches report an error. Existing directory separators and
output names retain their meaning.

`qlink` accepts SROFF objects and QLINK-style control files. It supports
archive selection, section ordering, and link-time relocation. The
output is a flat binary.
