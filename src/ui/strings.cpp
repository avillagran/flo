#include "ui/strings.h"

#include "core/xdg.h"
#include "fltk-omarchy/i18n.h"

#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace flo::ui {

// Defined in the generated flo_catalogs.cpp.
struct PackedCatalog {
    const char *code;
    std::uint32_t offset;
    std::uint32_t comp_size;
    std::uint32_t raw_size;
};

extern const unsigned char kCatalogDictComp[];
extern const std::uint32_t kCatalogDictCompSize;
extern const std::uint32_t kCatalogDictRawSize;
extern const unsigned char kCatalogBlob[];
extern const PackedCatalog kPackedCatalogs[];
extern const std::size_t kPackedCatalogCount;

namespace {

bool inflate_buffer(const unsigned char *src, std::uint32_t src_len, std::uint32_t dst_len,
                    const std::string *dict, std::string &out) {
    out.resize(dst_len);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK)
        return false;
    zs.next_in = const_cast<Bytef *>(src);
    zs.avail_in = static_cast<uInt>(src_len);
    zs.next_out = reinterpret_cast<Bytef *>(out.data());
    zs.avail_out = static_cast<uInt>(dst_len);
    int rc = inflate(&zs, Z_FINISH);
    if (rc == Z_NEED_DICT && dict && !dict->empty()) {
        if (inflateSetDictionary(&zs, reinterpret_cast<const Bytef *>(dict->data()),
                                 static_cast<uInt>(dict->size())) != Z_OK) {
            inflateEnd(&zs);
            return false;
        }
        rc = inflate(&zs, Z_FINISH);
    }
    const bool ok = (rc == Z_STREAM_END && zs.total_out == dst_len);
    inflateEnd(&zs);
    if (!ok)
        out.clear();
    return ok;
}

const PackedCatalog *find_packed(const std::string &code) {
    const PackedCatalog *begin = kPackedCatalogs;
    const PackedCatalog *end = kPackedCatalogs + kPackedCatalogCount;
    const PackedCatalog *it = std::lower_bound(
        begin, end, code, [](const PackedCatalog &p, const std::string &c) { return std::strcmp(p.code, c.c_str()) < 0; });
    if (it != end && code == it->code)
        return it;
    return nullptr;
}

std::string base_of(const std::string &code) { return code.substr(0, code.find('-')); }

std::string read_initial_language() {
    const std::string path = xdg::config_home() + "/omarchy/language";
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return "en";
    char buf[128];
    const std::size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    return fo::i18n::parse_language(std::string(buf, n));
}

struct CatalogLoader {
    // Pointer-stable storage for decompressed JSON strings passed to fo::i18n::add_catalog().
    std::deque<std::string> owned;
    std::vector<std::string> loaded_codes;
    bool registering = false;

    bool is_loaded(const std::string &code) const {
        return std::find(loaded_codes.begin(), loaded_codes.end(), code) != loaded_codes.end();
    }

    void load_for_language(const std::string &lang) {
        if (registering)
            return;
        std::vector<std::string> want{"en"};
        const std::string base = base_of(lang);
        if (base != "en")
            want.push_back(base);
        if (lang != want.back())
            want.push_back(lang);

        // Determine which catalogs actually need decompression.
        std::vector<const PackedCatalog *> todo;
        for (const auto &code : want) {
            if (is_loaded(code))
                continue;
            loaded_codes.push_back(code);
            if (const PackedCatalog *p = find_packed(code))
                todo.push_back(p);
        }
        if (todo.empty())
            return;

        // Decompress the shared key dictionary only for the duration of this call.
        std::string dict;
        if (!inflate_buffer(kCatalogDictComp, kCatalogDictCompSize, kCatalogDictRawSize, nullptr, dict))
            return;

        registering = true;
        for (const PackedCatalog *p : todo) {
            std::string json;
            if (inflate_buffer(kCatalogBlob + p->offset, p->comp_size, p->raw_size, &dict, json)) {
                owned.push_back(std::move(json));
                fo::i18n::add_catalog(p->code, owned.back().c_str());
            }
        }
        registering = false;
    }
};

CatalogLoader &loader() {
    static CatalogLoader l;
    return l;
}

} // namespace

// English carries the plural forms of counted strings; every other
// language of Omarchy's registry is decompressed on demand when selected.
void register_catalogs() {
    loader().load_for_language(read_initial_language());
    static bool hooked = false;
    if (!hooked) {
        hooked = true;
        fo::i18n::on_change([] { loader().load_for_language(fo::i18n::language()); });
    }
}

} // namespace flo::ui
