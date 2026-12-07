#include "core/portal_service.h"

#include "core/name_filter.h"
#include "core/uri.h"

#include <gio/gio.h>

namespace flo {

// --- Filters and options ----------------------------------------------------------

bool filter_matches(const PickerFilter &f, const std::string &name, const std::string &mime) {
    for (const auto &r : f.rules) {
        if (r.first == 0 && glob_match(r.second, name))
            return true;
        if (r.first == 1 && !mime.empty()) {
            const std::string &m = r.second;
            if (m == mime || m == "*/*" || m == "*")
                return true;
            if (m.size() > 2 && m.compare(m.size() - 2, 2, "/*") == 0 &&
                mime.compare(0, m.size() - 1, m.substr(0, m.size() - 1)) == 0)
                return true;
        }
    }
    return false;
}

namespace {

bool read_filter(GVariant *v, PickerFilter &out) {
    if (!v || !g_variant_is_of_type(v, G_VARIANT_TYPE("(sa(us))")))
        return false;
    const char *name = nullptr;
    GVariantIter *it = nullptr;
    g_variant_get(v, "(&sa(us))", &name, &it);
    out.name = name ? name : "";
    out.rules.clear();
    guint32 kind = 0;
    const char *pattern = nullptr;
    while (g_variant_iter_next(it, "(u&s)", &kind, &pattern))
        if (pattern && (kind == 0 || kind == 1))
            out.rules.emplace_back(kind, pattern);
    g_variant_iter_free(it);
    return true;
}

// A byte string as the portal sends paths: NUL-terminated "ay".
std::string read_bytes(GVariant *v) {
    if (!v || !g_variant_is_of_type(v, G_VARIANT_TYPE_BYTESTRING))
        return {};
    const char *s = g_variant_get_bytestring(v);
    return s ? std::string(s) : std::string();
}

GVariant *filter_variant(const PickerFilter &f) {
    GVariantBuilder rules;
    g_variant_builder_init(&rules, G_VARIANT_TYPE("a(us)"));
    for (const auto &r : f.rules)
        g_variant_builder_add(&rules, "(us)", r.first, r.second.c_str());
    return g_variant_new("(sa(us))", f.name.c_str(), &rules);
}

} // namespace

void parse_picker_options(GVariant *options, PickerRequest &out) {
    if (!options || !g_variant_is_of_type(options, G_VARIANT_TYPE_VARDICT))
        return;
    GVariantIter it;
    g_variant_iter_init(&it, options);
    const char *key = nullptr;
    GVariant *value = nullptr;
    PickerFilter current;
    bool has_current = false;
    while (g_variant_iter_next(&it, "{&sv}", &key, &value)) {
        const std::string k = key;
        if (k == "accept_label" && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
            out.accept_label = g_variant_get_string(value, nullptr);
        } else if (k == "multiple" && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            out.multiple = g_variant_get_boolean(value);
        } else if (k == "directory" && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            out.directory = g_variant_get_boolean(value);
        } else if (k == "modal" && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
            out.modal = g_variant_get_boolean(value);
        } else if (k == "filters" && g_variant_is_of_type(value, G_VARIANT_TYPE("a(sa(us))"))) {
            GVariantIter fi;
            g_variant_iter_init(&fi, value);
            GVariant *f = nullptr;
            while ((f = g_variant_iter_next_value(&fi))) {
                PickerFilter pf;
                if (read_filter(f, pf))
                    out.filters.push_back(pf);
                g_variant_unref(f);
            }
        } else if (k == "current_filter") {
            has_current = read_filter(value, current);
        } else if (k == "choices" && g_variant_is_of_type(value, G_VARIANT_TYPE("a(ssa(ss)s)"))) {
            GVariantIter ci;
            g_variant_iter_init(&ci, value);
            const char *id = nullptr, *label = nullptr, *def = nullptr;
            GVariantIter *opts = nullptr;
            while (g_variant_iter_next(&ci, "(&s&sa(ss)&s)", &id, &label, &opts, &def)) {
                out.choices.push_back({id ? id : "", label ? label : "", def ? def : ""});
                g_variant_iter_free(opts);
            }
        } else if (k == "current_folder") {
            out.current_folder = read_bytes(value);
        } else if (k == "current_name" && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
            out.current_name = g_variant_get_string(value, nullptr);
        } else if (k == "current_file") {
            out.current_file = read_bytes(value);
        } else if (k == "files" && g_variant_is_of_type(value, G_VARIANT_TYPE_BYTESTRING_ARRAY)) {
            gsize n = 0;
            const gchar **names = g_variant_get_bytestring_array(value, &n);
            for (gsize i = 0; i < n; ++i)
                if (names[i] && *names[i])
                    out.files.emplace_back(names[i]);
            g_free(names);
        }
        g_variant_unref(value);
    }
    if (has_current) {
        for (size_t i = 0; i < out.filters.size(); ++i)
            if (out.filters[i] == current)
                out.current_filter = int(i);
        if (out.current_filter < 0) {
            out.filters.push_back(current);
            out.current_filter = int(out.filters.size()) - 1;
        }
    }
    // A file being saved again names its folder and name.
    if (out.kind == PickerRequest::Kind::Save && !out.current_file.empty() && out.current_file[0] == '/') {
        size_t slash = out.current_file.rfind('/');
        if (out.current_folder.empty())
            out.current_folder = slash == 0 ? "/" : out.current_file.substr(0, slash);
        if (out.current_name.empty())
            out.current_name = out.current_file.substr(slash + 1);
    }
}

GVariant *picker_results(const PickerRequest &req, const PickerResult &res) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    if (res.response == 0) {
        GVariantBuilder uris;
        g_variant_builder_init(&uris, G_VARIANT_TYPE_STRING_ARRAY);
        for (const auto &u : res.uris)
            g_variant_builder_add(&uris, "s", u.c_str());
        g_variant_builder_add(&b, "{sv}", "uris", g_variant_builder_end(&uris));
        if (res.filter >= 0 && res.filter < int(req.filters.size()))
            g_variant_builder_add(&b, "{sv}", "current_filter", filter_variant(req.filters[size_t(res.filter)]));
        if (!req.choices.empty()) {
            GVariantBuilder ch;
            g_variant_builder_init(&ch, G_VARIANT_TYPE("a(ss)"));
            for (const auto &c : req.choices)
                g_variant_builder_add(&ch, "(ss)", c.id.c_str(), c.value.c_str());
            g_variant_builder_add(&b, "{sv}", "choices", g_variant_builder_end(&ch));
        }
    }
    return g_variant_builder_end(&b);
}

// --- Choosing ---------------------------------------------------------------------

std::string picker_choice(const PickerRequest &req, const std::string &folder, const std::vector<std::string> &marked,
                          const std::vector<bool> &marked_dirs, const std::string &name, std::vector<std::string> &uris,
                          std::string &navigate) {
    uris.clear();
    navigate.clear();
    auto join = [](const std::string &dir, const std::string &leaf) {
        return dir.size() > 1 && dir.back() != '/' ? dir + "/" + leaf : dir == "/" ? "/" + leaf : dir + leaf;
    };
    std::vector<std::string> dirs, files;
    for (size_t i = 0; i < marked.size(); ++i)
        (i < marked_dirs.size() && marked_dirs[i] ? dirs : files).push_back(marked[i]);
    switch (req.kind) {
    case PickerRequest::Kind::Open:
        if (req.directory) {
            if (dirs.empty() && !files.empty())
                return "Select a folder";
            if (dirs.empty())
                dirs.push_back(folder);
            for (const auto &d : dirs) {
                uris.push_back(path_to_uri(d));
                if (!req.multiple)
                    break;
            }
            return {};
        }
        if (files.empty()) {
            if (dirs.size() == 1) {
                navigate = dirs[0];
                return {};
            }
            return "Select a file";
        }
        for (const auto &f : files) {
            uris.push_back(path_to_uri(f));
            if (!req.multiple)
                break;
        }
        return {};
    case PickerRequest::Kind::Save: {
        if (name.empty())
            return "Type a name";
        if (name.find('/') != std::string::npos || name == "." || name == "..")
            return "A name can't contain \"/\"";
        uris.push_back(path_to_uri(join(folder, name)));
        return {};
    }
    case PickerRequest::Kind::SaveFiles: {
        std::string into = dirs.size() == 1 && files.empty() ? dirs[0] : folder;
        for (const auto &f : req.files) {
            if (f.find('/') != std::string::npos)
                continue;
            uris.push_back(path_to_uri(join(into, f)));
        }
        return uris.empty() ? std::string("Nothing to save") : std::string();
    }
    }
    return {};
}

} // namespace flo
