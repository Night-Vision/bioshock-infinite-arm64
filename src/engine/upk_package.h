/**
 * upk_package.h — BioShock Infinite UE3 (.xxx / .upk) Package Reader (Phase 7)
 *
 * Parses FPackageFileSummary (magic 0x9E2A83C1, version 727/75), NameTable,
 * and provides zlib decompression (verified via Context7 /madler/zlib).
 */
#pragma once
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

static constexpr uint32_t UE3_PACKAGE_MAGIC = 0x9E2A83C1u;

struct FCompressedChunk {
    uint32_t uncompressed_offset;
    uint32_t uncompressed_size;
    uint32_t compressed_offset;
    uint32_t compressed_size;
};

struct FPackageSummary {
    uint32_t magic;
    uint16_t file_version;
    uint16_t licensee_version;
    uint32_t total_header_size;
    std::string folder_name;
    uint32_t package_flags;
    uint32_t name_count;
    uint32_t name_offset;
    uint32_t export_count;
    uint32_t export_offset;
    uint32_t import_count;
    uint32_t import_offset;
    uint32_t depends_offset;
    uint32_t engine_version;
    uint32_t cooker_version;
    uint32_t compression_flags;
    std::vector<FCompressedChunk> chunks;
};

struct FNameEntry {
    std::string name;
    uint64_t    flags;
};

struct FObjectImport {
    int32_t class_package_idx;
    int32_t class_package_num;
    int32_t class_name_idx;
    int32_t class_name_num;
    int32_t outer_index;
    int32_t object_name_idx;
    int32_t object_name_num;
};

struct FObjectExport {
    int32_t  class_index;
    int32_t  super_index;
    int32_t  outer_index;
    int32_t  object_name_idx;
    int32_t  object_name_num;
    int32_t  archetype_index;
    uint64_t object_flags;
    int32_t  serial_size;
    int32_t  serial_offset;
    uint32_t export_flags;
    std::vector<int32_t> generation_net_object_count;
};

class FUpkPackage {
public:
    bool load_summary_and_names(const std::string& ue3_path);

    const FPackageSummary& summary() const { return summary_; }
    const std::vector<FNameEntry>& names() const { return names_; }
    const std::vector<FObjectImport>& imports() const { return imports_; }
    const std::vector<FObjectExport>& exports() const { return exports_; }

    const char* name_at(int32_t idx) const {
        if (idx < 0 || (size_t)idx >= names_.size()) return "<invalid>";
        return names_[(size_t)idx].name.c_str();
    }

    /* Context7-verified zlib inflate & LZO1X decompress helpers for UE3 chunks */
    static bool zlib_decompress(const uint8_t* src, size_t src_len,
                                uint8_t* dst, size_t dst_len);
    static bool lzo1x_decompress(const uint8_t* src, size_t src_len,
                                 uint8_t* dst, size_t* dst_len);

private:
    FPackageSummary summary_{};
    std::vector<FNameEntry> names_;
    std::vector<FObjectImport> imports_;
    std::vector<FObjectExport> exports_;
};
