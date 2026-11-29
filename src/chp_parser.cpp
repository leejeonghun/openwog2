#include "chp_parser.h"
#include "fileutil.h"
#include <cstdio>
#include <cstring>
#include <algorithm>

CHPParser::CHPParser() = default;
CHPParser::~CHPParser() = default;

// sub_2DE6F: RLE decompression matching CHP.ASM.
bool CHPParser::decompress_rle(const uint8_t* data, size_t size,
                               std::vector<uint8_t>& output, int max_size) {
    output.assign(max_size, 0);

    if (!data || size < (size_t)CHP_HEADER_SIZE) {
        error_ = "Failed to seek to RLE offset";
        return false;
    }

    size_t pos = CHP_HEADER_SIZE;
    int esi = 0;
    while (esi < max_size && pos < size) {
        uint8_t b = data[pos++];

        if ((b & 0xC0) == CHP_RLE_MARKER) {
            int count = b & CHP_RLE_COUNT_MASK;
            if (pos >= size) break;
            uint8_t value = data[pos++];

            for (int i = 0; i < count && esi < max_size; i++) {
                output[esi++] = value;
            }
        } else {
            output[esi++] = b;
        }
    }

    fprintf(stderr, "CHP: RLE decompressed %d bytes (target: %d)\n", esi, max_size);
    return esi > 0;
}

// Reads the 768-byte RGB palette stored in the last 768 bytes of the file and scales
// each component to the 6-bit DAC range the renderer expects.
bool CHPParser::read_palette(const uint8_t* data, size_t size) {
    if (!data || size < (size_t)CHP_PALETTE_SIZE) {
        error_ = "Failed to seek to palette";
        return false;
    }

    const uint8_t* rgb = data + (size - CHP_PALETTE_SIZE);
    for (int i = 0; i < 256; i++) {
        palette_[i][0] = rgb[i * 3 + 0] >> 2;
        palette_[i][1] = rgb[i * 3 + 1] >> 2;
        palette_[i][2] = rgb[i * 3 + 2] >> 2;
    }

    return true;
}

bool CHPParser::load_memory(const uint8_t* data, size_t size) {
    memset(palette_, 0, sizeof(palette_));
    if (!data || size < (size_t)CHP_HEADER_SIZE) {
        error_ = "File too small";
        return false;
    }

    if (size >= (size_t)(CHP_HEADER_SIZE + CHP_PALETTE_SIZE)) {
        read_palette(data, size);
    }

    // Map buffer: 960 * 700 = 672000 bytes; sub_2DE6F allocates 0xA6040 = 680000.
    constexpr int MAX_MAP_SIZE = 680000;
    return decompress_rle(data, size, map_data_, MAX_MAP_SIZE);
}

bool CHPParser::load(const std::string& filepath) {
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) {
        error_ = "Cannot open file: " + filepath;
        return false;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        error_ = "Seek failed: " + filepath;
        fclose(fp);
        return false;
    }
    long file_size = ftell(fp);
    if (file_size < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        error_ = "Seek failed: " + filepath;
        fclose(fp);
        return false;
    }

    if (file_size < CHP_HEADER_SIZE) {
        error_ = "File too small";
        fclose(fp);
        return false;
    }

    std::vector<uint8_t> raw((size_t)file_size);
    bool read_ok = fread(raw.data(), 1, raw.size(), fp) == raw.size();
    fclose(fp);
    if (!read_ok) {
        error_ = "Read failed: " + filepath;
        return false;
    }

    return load_memory(raw.data(), raw.size());
}

bool CHPParser::load_palette_file(const std::string& filepath) {
    FILE* fp = fopen(filepath.c_str(), "rb");
    if (!fp) return false;

    uint8_t pal_data[768];
    if (fread(pal_data, 1, 768, fp) != 768) {
        fclose(fp);
        return false;
    }
    fclose(fp);

    for (int i = 0; i < 256; i++) {
        palette_[i][0] = pal_data[i * 3 + 0];
        palette_[i][1] = pal_data[i * 3 + 1];
        palette_[i][2] = pal_data[i * 3 + 2];
    }
    return true;
}