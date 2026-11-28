#pragma once

// BCPack: the lossless packing of BC1-BC7 block streams that the console's
// DirectStorage hardware unpacks (DirectStorage compression options bits
// 1-4 = the BC format number, bit 0 = zlib first). Decode only; no BC2.
//
// Ported from VIctory / Neptune VI (crates/victory-formats/src/bcpack.rs,
// GPL-3.0-or-later; by the VIctory and Neptune contributors - see
// https://github.com/fxceless/victory-fork). The format's constant tables
// (entropy models, rank tables, BC7 control codes, dictionaries; 77982
// bytes) are not part of this repository: they are loaded at run time from
// XBEM_BCPACK_TABLES or ~/.local/share/xbem/bcpack-tables.bin.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace xbem::bcpack {

struct Tables;

// Parses a table file's bytes; null and `error` set when they are not valid.
std::shared_ptr<const Tables> parse_tables(const uint8_t* bytes, size_t size, std::string* error);

// The tables from XBEM_BCPACK_TABLES or ~/.local/share/xbem/bcpack-tables.bin,
// loaded once; null (and the reason in `error`) without them.
std::shared_ptr<const Tables> default_tables(std::string* error = nullptr);

// Bytes of a valid table file.
size_t tables_size();

// Unpacks `src` (BC format `bc`: 1 and 3-7) into `dst`, whose size gives the
// block count (8-byte blocks for BC1/BC4, 16 for the others). Bytes after the
// last one the stream needs are ignored. False (and `error`) for a stream
// that is corrupt or ends early.
bool decode(int bc, const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size, const Tables& tables,
            std::string* error = nullptr);

// Block bytes of BC format `bc` (0 for an unsupported one).
size_t block_bytes(int bc);

}  // namespace xbem::bcpack
