/**
 * upk_package.cpp — BioShock Infinite UE3 (.xxx / .upk) Package Reader (Phase 7)
 */
#include "upk_package.h"
#include "file_manager.h"
#include <zlib.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>

namespace {
class BinReader {
public:
    BinReader(const uint8_t* data, size_t size) : data_(data), size_(size), pos_(0) {}

    bool seek(size_t offset) {
        if (offset > size_) return false;
        pos_ = offset;
        return true;
    }

    bool read_bytes(void* dst, size_t n) {
        if (pos_ + n > size_) return false;
        std::memcpy(dst, data_ + pos_, n);
        pos_ += n;
        return true;
    }

    template <typename T>
    bool read(T& out) {
        return read_bytes(&out, sizeof(T));
    }

    bool read_fstring(std::string& out) {
        int32_t len = 0;
        if (!read(len)) return false;
        if (len == 0) { out.clear(); return true; }
        if (len > 0) {
            if ((size_t)len > size_ - pos_) return false;
            out.assign((const char*)(data_ + pos_), (size_t)len);
            if (!out.empty() && out.back() == '\0') out.pop_back();
            pos_ += (size_t)len;
            return true;
        }
        size_t u16_count = (size_t)(-len);
        if (u16_count * 2 > size_ - pos_) return false;
        out.clear();
        for (size_t i = 0; i < u16_count; i++) {
            uint16_t ch = 0;
            read(ch);
            if (ch != 0) out.push_back((char)(ch & 0x7f));
        }
        return true;
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_;
};

/* Decompress a UE3 FCompressedChunkBlock sequence (0x9E2A83C1 + BlockSize + CompSize + UncompSize) */
static bool decompress_ue3_chunk(const uint8_t* raw, size_t raw_sz,
                                 const FCompressedChunk& chunk, uint32_t comp_flags,
                                 std::vector<uint8_t>& out_buf) {
    if (chunk.compressed_offset + chunk.compressed_size > raw_sz) return false;
    BinReader cr(raw + chunk.compressed_offset, chunk.compressed_size);

    uint32_t tag = 0, block_size = 0, total_comp = 0, total_uncomp = 0;
    if (!cr.read(tag) || tag != UE3_PACKAGE_MAGIC) return false;
    if (!cr.read(block_size) || !cr.read(total_comp) || !cr.read(total_uncomp)) return false;
    if (block_size == 0 || total_uncomp != chunk.uncompressed_size) return false;

    uint32_t num_blocks = (total_uncomp + block_size - 1) / block_size;
    std::vector<std::pair<uint32_t, uint32_t>> blocks(num_blocks);
    for (uint32_t i = 0; i < num_blocks; i++) {
        if (!cr.read(blocks[i].first) || !cr.read(blocks[i].second)) return false;
    }

    out_buf.resize(total_uncomp);
    size_t dst_off = 0;
    size_t src_off = 16 + num_blocks * 8;

    for (uint32_t i = 0; i < num_blocks; i++) {
        uint32_t b_comp = blocks[i].first;
        uint32_t b_uncomp = blocks[i].second;
        if (src_off + b_comp > chunk.compressed_size || dst_off + b_uncomp > total_uncomp) {
            return false;
        }
        const uint8_t* src_ptr = raw + chunk.compressed_offset + src_off;
        uint8_t* dst_ptr = out_buf.data() + dst_off;

        if (comp_flags == 1) {
            if (!FUpkPackage::zlib_decompress(src_ptr, b_comp, dst_ptr, b_uncomp)) return false;
        } else if (comp_flags == 2) {
            size_t actual = b_uncomp;
            if (!FUpkPackage::lzo1x_decompress(src_ptr, b_comp, dst_ptr, &actual)) return false;
        } else {
            return false;
        }
        src_off += b_comp;
        dst_off += b_uncomp;
    }
    return true;
}
} // namespace

bool FUpkPackage::load_summary_and_names(const std::string& ue3_path) {
    uint8_t* raw_alloc = nullptr;
    size_t raw_sz = 0;
    if (!bs_fs_read_file(ue3_path.c_str(), &raw_alloc, &raw_sz)) {
        return false;
    }

    /* Whole-file compressed .xxx (e.g. Startup.xxx, Engine.xxx):
     * offset 0x04 is BlockSize (0x00020000) instead of FileVersion (727/75). */
    std::vector<uint8_t> whole_decomp;
    const uint8_t* raw = raw_alloc;
    if (raw_sz >= 16) {
        uint32_t magic0 = 0, word1 = 0;
        std::memcpy(&magic0, raw, 4);
        std::memcpy(&word1, raw + 4, 4);
        if (magic0 == UE3_PACKAGE_MAGIC && word1 == 0x00020000u) {
            uint32_t total_comp = 0, total_uncomp = 0;
            std::memcpy(&total_comp, raw + 8, 4);
            std::memcpy(&total_uncomp, raw + 12, 4);
            FCompressedChunk whole_chunk{0, total_uncomp, 0, (uint32_t)raw_sz};
            if (!decompress_ue3_chunk(raw, raw_sz, whole_chunk, 2, whole_decomp)) {
                std::fprintf(stderr, "[upk] whole_chunk decomp failed for %s\n", ue3_path.c_str());
                std::free(raw_alloc);
                return false;
            }
            raw = whole_decomp.data();
            raw_sz = whole_decomp.size();
        }
    }

    BinReader r(raw, raw_sz);
    bool ok = false;
    do {
        if (!r.read(summary_.magic) || summary_.magic != UE3_PACKAGE_MAGIC) break;
        if (!r.read(summary_.file_version)) break;
        if (!r.read(summary_.licensee_version)) break;
        uint32_t bsi_extra = 0;
        if (!r.read(bsi_extra)) break;
        if (!r.read(summary_.total_header_size)) break;
        if (!r.read_fstring(summary_.folder_name)) break;
        if (!r.read(summary_.package_flags)) break;
        if (!r.read(summary_.name_count)) break;
        if (!r.read(summary_.name_offset)) break;
        if (!r.read(summary_.export_count)) break;
        if (!r.read(summary_.export_offset)) break;
        if (!r.read(summary_.import_count)) break;
        if (!r.read(summary_.import_offset)) break;
        if (!r.read(summary_.depends_offset)) break;

        uint32_t thumb_off = 0;
        uint8_t guid[16]{};
        if (!r.read(thumb_off) || !r.read_bytes(guid, 16)) break;

        uint32_t gen_count = 0;
        if (!r.read(gen_count) || gen_count > 64) break;
        for (uint32_t i = 0; i < gen_count; i++) {
            uint32_t g[3]{};
            if (!r.read_bytes(g, sizeof(g))) { gen_count = 65; break; }
        }
        if (gen_count > 64) break;

        if (!r.read(summary_.engine_version)) break;
        if (!r.read(summary_.cooker_version)) break;
        if (!r.read(summary_.compression_flags)) break;

        uint32_t chunk_count = 0;
        if (!r.read(chunk_count) || chunk_count > 1024) break;
        summary_.chunks.resize(chunk_count);
        for (uint32_t i = 0; i < chunk_count; i++) {
            if (!r.read(summary_.chunks[i])) { chunk_count = 1025; break; }
        }
        if (chunk_count > 1024) break;

        /* Locate NameTable either directly in raw file or in decompressed Chunk 0 */
        const uint8_t* table_buf = raw;
        size_t table_sz = raw_sz;
        size_t table_base_off = 0;
        std::vector<uint8_t> decomp_chunk0;

        if (summary_.compression_flags != 0 && !summary_.chunks.empty()) {
            if (!decompress_ue3_chunk(raw, raw_sz, summary_.chunks[0],
                                      summary_.compression_flags, decomp_chunk0)) {
                break;
            }
            table_buf = decomp_chunk0.data();
            table_sz = decomp_chunk0.size();
            table_base_off = summary_.chunks[0].uncompressed_offset;
        }

        if (summary_.name_offset < table_base_off) break;
        BinReader nr(table_buf, table_sz);
        if (!nr.seek(summary_.name_offset - table_base_off)) break;

        names_.clear();
        names_.reserve(summary_.name_count);
        for (uint32_t i = 0; i < summary_.name_count; i++) {
            FNameEntry e{};
            if (!nr.read_fstring(e.name) || !nr.read(e.flags)) break;
            names_.push_back(std::move(e));
        }
        if (names_.size() != summary_.name_count) {
            std::fprintf(stderr, "[upk] %s name fail %zu/%u\n", ue3_path.c_str(), names_.size(), summary_.name_count);
            break;
        }

        /* Parse ImportTable (28 bytes per FObjectImport) */
        if (summary_.import_offset < table_base_off ||
            !nr.seek(summary_.import_offset - table_base_off)) break;
        imports_.clear();
        imports_.reserve(summary_.import_count);
        for (uint32_t i = 0; i < summary_.import_count; i++) {
            FObjectImport imp{};
            if (!nr.read(imp.class_package_idx) || !nr.read(imp.class_package_num) ||
                !nr.read(imp.class_name_idx)    || !nr.read(imp.class_name_num) ||
                !nr.read(imp.outer_index)       ||
                !nr.read(imp.object_name_idx)   || !nr.read(imp.object_name_num)) break;
            imports_.push_back(imp);
        }
        if (imports_.size() != summary_.import_count) break;

        /* Parse ExportTable */
        if (summary_.export_offset < table_base_off ||
            !nr.seek(summary_.export_offset - table_base_off)) break;
        exports_.clear();
        exports_.reserve(summary_.export_count);
        for (uint32_t i = 0; i < summary_.export_count; i++) {
            FObjectExport exp{};
            uint32_t has_net_tail = 0;
            if (!nr.read(exp.class_index)     || !nr.read(exp.super_index) ||
                !nr.read(exp.outer_index)     || !nr.read(exp.object_name_idx) ||
                !nr.read(exp.object_name_num) || !nr.read(exp.archetype_index) ||
                !nr.read(exp.object_flags)    || !nr.read(exp.serial_size) ||
                !nr.read(exp.serial_offset)   || !nr.read(exp.export_flags) ||
                !nr.read(has_net_tail)        || has_net_tail > 64) {
                std::fprintf(stderr, "[upk] %s fail at exp %u/%u (prev_flags=0x%x, tail=%u)\n",
                             ue3_path.c_str(), i, summary_.export_count,
                             exports_.empty() ? 0 : exports_.back().export_flags, has_net_tail);
                break;
            }
            if (has_net_tail > 0) {
                uint32_t net_count = 0;
                if (!nr.read(net_count) || net_count > 64) break;
                exp.generation_net_object_count.resize(net_count);
                for (uint32_t g = 0; g < net_count; g++) {
                    if (!nr.read(exp.generation_net_object_count[g])) { net_count = 65; break; }
                }
                if (net_count > 64) break;
                uint8_t pkg_tail[20]{}; /* PackageGuid (16) + PackageFlags (4) */
                if (!nr.read_bytes(pkg_tail, sizeof(pkg_tail))) break;
            }
            exports_.push_back(std::move(exp));
        }
        ok = (exports_.size() == summary_.export_count);
        if (!ok) {
            std::fprintf(stderr, "[upk] %s export fail %zu/%u (comp=%u chunks=%zu)\n",
                         ue3_path.c_str(), exports_.size(), summary_.export_count,
                         summary_.compression_flags, summary_.chunks.size());
        }
    } while (false);

    std::free(raw_alloc);
    return ok;
}

bool FUpkPackage::zlib_decompress(const uint8_t* src, size_t src_len,
                                  uint8_t* dst, size_t dst_len) {
    if (!src || !dst || src_len == 0 || dst_len == 0) return false;
    z_stream strm{};
    strm.zalloc   = Z_NULL;
    strm.zfree    = Z_NULL;
    strm.opaque   = Z_NULL;
    strm.avail_in = (uInt)src_len;
    strm.next_in  = (Bytef*)src;

    if (inflateInit(&strm) != Z_OK) return false;
    strm.avail_out = (uInt)dst_len;
    strm.next_out  = (Bytef*)dst;

    int ret = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    return ret == Z_STREAM_END;
}

/* Minimal LZO1X decompressor for UE3 CompressionFlags == 2 */
bool FUpkPackage::lzo1x_decompress(const uint8_t* src, size_t src_len,
                                   uint8_t* dst, size_t* dst_len) {
    if (!src || !dst || !dst_len || src_len == 0) return false;
    const uint8_t* ip = src;
    const uint8_t* const ip_end = src + src_len;
    uint8_t* op = dst;
    uint8_t* const op_end = dst + *dst_len;
    const uint8_t* m_pos = nullptr;
    size_t t = 0;

    if (*ip > 17) {
        t = (size_t)(*ip++ - 17);
        if (t < 4) goto match_next;
        if (op + t > op_end || ip + t > ip_end) return false;
        do { *op++ = *ip++; } while (--t > 0);
        goto first_literal_run;
    }

    for (;;) {
        if (ip >= ip_end) return false;
        t = *ip++;
        if (t >= 16) goto match;
        if (t == 0) {
            while (ip < ip_end && *ip == 0) { t += 255; ip++; }
            if (ip >= ip_end) return false;
            t += 15 + *ip++;
        }
        t += 3;
        if (op + t > op_end || ip + t > ip_end) return false;
        do { *op++ = *ip++; } while (--t > 0);

    first_literal_run:
        if (ip >= ip_end) return false;
        t = *ip++;
        if (t >= 16) goto match;
        m_pos = op - (1 + 0x0800);
        m_pos -= t >> 2;
        if (ip >= ip_end) return false;
        m_pos -= (size_t)(*ip++) << 2;
        if (m_pos < dst || op + 3 > op_end) return false;
        *op++ = *m_pos++; *op++ = *m_pos++; *op++ = *m_pos++;
        goto match_done;

        for (;;) {
        match:
            if (t >= 64) {
                m_pos = op - 1;
                m_pos -= (t >> 2) & 7;
                if (ip >= ip_end) return false;
                m_pos -= (size_t)(*ip++) << 3;
                t = (t >> 5) - 1;
                goto copy_match;
            } else if (t >= 32) {
                t &= 31;
                if (t == 0) {
                    while (ip < ip_end && *ip == 0) { t += 255; ip++; }
                    if (ip >= ip_end) return false;
                    t += 31 + *ip++;
                }
                if (ip + 2 > ip_end) return false;
                m_pos = op - 1;
                m_pos -= ((size_t)ip[0] + ((size_t)ip[1] << 8)) >> 2;
                ip += 2;
            } else if (t >= 16) {
                m_pos = op;
                m_pos -= (t & 8) << 11;
                t &= 7;
                if (t == 0) {
                    while (ip < ip_end && *ip == 0) { t += 255; ip++; }
                    if (ip >= ip_end) return false;
                    t += 7 + *ip++;
                }
                if (ip + 2 > ip_end) return false;
                m_pos -= ((size_t)ip[0] + ((size_t)ip[1] << 8)) >> 2;
                ip += 2;
                if (m_pos == op) {
                    *dst_len = (size_t)(op - dst);
                    return true;
                }
                m_pos -= 0x4000;
            } else {
                m_pos = op - 1;
                m_pos -= t >> 2;
                if (ip >= ip_end) return false;
                m_pos -= (size_t)(*ip++) << 2;
                if (m_pos < dst || op + 2 > op_end) return false;
                *op++ = *m_pos++; *op++ = *m_pos++;
                goto match_done;
            }

        copy_match:
            t += 2;
            if (m_pos < dst || op + t > op_end) return false;
            do { *op++ = *m_pos++; } while (--t > 0);

        match_done:
            t = ip[-2] & 3;
            if (t == 0) break;
        match_next:
            if (op + t > op_end || ip + t > ip_end) return false;
            do { *op++ = *ip++; } while (--t > 0);
            if (ip >= ip_end) return false;
            t = *ip++;
        }
    }
}
