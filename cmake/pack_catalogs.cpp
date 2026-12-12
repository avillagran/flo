// Build-time packer for i18n/*.json translation catalogs.
//
// Minifies each JSON catalog, builds a shared preset dictionary from the
// English source keys, compresses the dictionary and every catalog with zlib
// (level 9), and emits a C++ translation unit containing read-only byte
// arrays and a lookup table. Only rewrites the output file when its contents
// change.
//
// Usage: flo-pack-catalogs <i18n-dir> <output.cpp>
#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <set>
#include <string>
#include <vector>

namespace {

bool read_all(const std::string &path, std::string &out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    out.clear();
    char buf[16384];
    for (;;) {
        std::size_t n = std::fread(buf, 1, sizeof buf, f);
        if (n > 0)
            out.append(buf, n);
        if (n < sizeof buf)
            break;
    }
    const bool ok = !std::ferror(f);
    std::fclose(f);
    return ok;
}

// Strips ASCII whitespace outside JSON string literals.
std::string minify_json(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    bool in_str = false;
    bool esc = false;
    for (unsigned char c : in) {
        if (in_str) {
            out.push_back(static_cast<char>(c));
            if (esc)
                esc = false;
            else if (c == '\\')
                esc = true;
            else if (c == '"')
                in_str = false;
        } else {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
                continue;
            out.push_back(static_cast<char>(c));
            if (c == '"')
                in_str = true;
        }
    }
    return out;
}

// Collects top-level object keys ("key":) from minified JSON so all catalogs
// share one preset zlib dictionary instead of repeating English source keys.
void collect_top_keys(const std::string &mini, std::set<std::string> &keys) {
    int depth = 0;
    std::size_t i = 0;
    const std::size_t n = mini.size();
    while (i < n) {
        char c = mini[i];
        if (c == '{') {
            ++depth;
            ++i;
        } else if (c == '}') {
            --depth;
            ++i;
        } else if (c == '"') {
            std::size_t start = i++;
            bool esc = false;
            while (i < n) {
                char sc = mini[i++];
                if (esc)
                    esc = false;
                else if (sc == '\\')
                    esc = true;
                else if (sc == '"')
                    break;
            }
            if (depth == 1 && i < n && mini[i] == ':')
                keys.insert(mini.substr(start, i - start + 1)); // includes quotes and ':'
        } else {
            ++i;
        }
    }
}

std::vector<unsigned char> zlib_compress(const std::string &in, const std::string *dict) {
    z_stream zs{};
    if (deflateInit(&zs, Z_BEST_COMPRESSION) != Z_OK) {
        std::fprintf(stderr, "flo-pack-catalogs: deflateInit failed\n");
        std::exit(1);
    }
    if (dict && !dict->empty()) {
        if (deflateSetDictionary(&zs, reinterpret_cast<const Bytef *>(dict->data()),
                                 static_cast<uInt>(dict->size())) != Z_OK) {
            std::fprintf(stderr, "flo-pack-catalogs: deflateSetDictionary failed\n");
            std::exit(1);
        }
    }
    std::vector<unsigned char> out(deflateBound(&zs, static_cast<uLong>(in.size())) + 64);
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    int rc = deflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END) {
        std::fprintf(stderr, "flo-pack-catalogs: deflate failed (%d)\n", rc);
        std::exit(1);
    }
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

void append_bytes_array(std::string &dst, const char *name, const std::vector<unsigned char> &bytes) {
    dst += "extern const unsigned char ";
    dst += name;
    dst += "[] = {\n";
    char buf[16];
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i % 16 == 0)
            dst += "  ";
        std::snprintf(buf, sizeof buf, "0x%02x,", bytes[i]);
        dst += buf;
        if (i % 16 == 15 || i + 1 == bytes.size())
            dst += '\n';
    }
    dst += "};\n";
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <i18n-dir> <output.cpp>\n", argv[0]);
        return 2;
    }
    const std::string src_dir = argv[1];
    const std::string out_path = argv[2];

    DIR *dir = opendir(src_dir.c_str());
    if (!dir) {
        std::fprintf(stderr, "flo-pack-catalogs: cannot open %s\n", src_dir.c_str());
        return 1;
    }
    std::vector<std::string> codes;
    while (dirent *d = readdir(dir)) {
        std::string name = d->d_name;
        if (name.size() <= 5 || name.compare(name.size() - 5, 5, ".json") != 0)
            continue;
        std::string code = name.substr(0, name.size() - 5);
        if (code == "strings")
            continue;
        codes.push_back(std::move(code));
    }
    closedir(dir);
    std::sort(codes.begin(), codes.end());

    struct RawCatalog {
        std::string code;
        std::string mini;
    };
    std::vector<RawCatalog> catalogs;
    catalogs.reserve(codes.size());
    std::set<std::string> all_keys;

    for (const auto &code : codes) {
        std::string raw;
        const std::string path = src_dir + "/" + code + ".json";
        if (!read_all(path, raw)) {
            std::fprintf(stderr, "flo-pack-catalogs: cannot read %s\n", path.c_str());
            return 1;
        }
        std::string mini = minify_json(raw);
        collect_top_keys(mini, all_keys);
        catalogs.push_back({code, std::move(mini)});
    }

    // Build preset dictionary (at most 32 KiB, zlib's sliding window limit).
    std::string dict;
    dict.reserve(32768);
    for (const auto &k : all_keys) {
        if (dict.size() + k.size() > 32768)
            break;
        dict += k;
    }
    const std::vector<unsigned char> dict_comp = zlib_compress(dict, nullptr);

    struct EntryMeta {
        std::string code;
        std::uint32_t offset;
        std::uint32_t comp_size;
        std::uint32_t raw_size;
    };
    std::vector<unsigned char> blob;
    std::vector<EntryMeta> table;
    table.reserve(catalogs.size());

    for (const auto &cat : catalogs) {
        std::vector<unsigned char> comp = zlib_compress(cat.mini, &dict);
        EntryMeta m;
        m.code = cat.code;
        m.offset = static_cast<std::uint32_t>(blob.size());
        m.comp_size = static_cast<std::uint32_t>(comp.size());
        m.raw_size = static_cast<std::uint32_t>(cat.mini.size());
        blob.insert(blob.end(), comp.begin(), comp.end());
        table.push_back(std::move(m));
    }

    std::string body;
    body.reserve(blob.size() * 6 + 4096);
    body += "// Generated from i18n/*.json by cmake/pack_catalogs.cpp. Do not edit.\n";
    body += "#include <cstddef>\n#include <cstdint>\n\n";
    body += "namespace flo::ui {\n\n";
    body += "struct PackedCatalog {\n";
    body += "    const char *code;\n";
    body += "    std::uint32_t offset;\n";
    body += "    std::uint32_t comp_size;\n";
    body += "    std::uint32_t raw_size;\n";
    body += "};\n\n";
    append_bytes_array(body, "kCatalogDictComp", dict_comp);
    body += "extern const std::uint32_t kCatalogDictCompSize = " + std::to_string(dict_comp.size()) + ";\n";
    body += "extern const std::uint32_t kCatalogDictRawSize = " + std::to_string(dict.size()) + ";\n\n";
    append_bytes_array(body, "kCatalogBlob", blob);
    body += "\nextern const PackedCatalog kPackedCatalogs[] = {\n";
    char line[256];
    for (const auto &m : table) {
        std::snprintf(line, sizeof line, "  {\"%s\", %uU, %uU, %uU},\n",
                      m.code.c_str(), m.offset, m.comp_size, m.raw_size);
        body += line;
    }
    body += "};\n";
    body += "extern const std::size_t kPackedCatalogCount = " + std::to_string(table.size()) + ";\n\n";
    body += "} // namespace flo::ui\n";

    std::string old;
    if (read_all(out_path, old) && old == body)
        return 0;

    FILE *out = std::fopen(out_path.c_str(), "wb");
    if (!out) {
        std::fprintf(stderr, "flo-pack-catalogs: cannot write %s\n", out_path.c_str());
        return 1;
    }
    const bool ok = std::fwrite(body.data(), 1, body.size(), out) == body.size();
    std::fclose(out);
    if (!ok) {
        std::fprintf(stderr, "flo-pack-catalogs: write failed for %s\n", out_path.c_str());
        return 1;
    }
    return 0;
}
