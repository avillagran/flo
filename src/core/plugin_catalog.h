// The official plugins: the list built into this Flo, brought up to date by
// plugins/catalog.json in Flo's repository, so that a plugin is marked as
// tested, or withdrawn, with a commit and no new release. In a distribution
// package that file can only take plugins out (fixed_plugins()).
#pragma once

#include <string>
#include <vector>

namespace flo::plugins {

struct CatalogPlugin {
    std::string id, name, description, icon, group;
    bool arch_specific = false, linux_only = false;
    std::string tested; // the first version it is out of beta in; "" for none
    bool beta() const;  // not tested yet with this Flo's version
};

// The built-in list with what the last catalog fetched says. No network.
std::vector<CatalogPlugin> catalog();

// Whether this build offers the plugins still in beta: Flo's own builds do,
// distribution packages (-DFLO_BETA_PLUGINS=OFF) only the tested ones.
bool beta_offered();

// Whether the plugins are the ones this build was reviewed with, as in
// distribution packages (-DFLO_LIVE_PLUGINS=OFF): the catalog fetched can
// withdraw a plugin or make it a beta again, never add one nor take one out of
// beta, and only plugins of this Flo's version are installed.
bool fixed_plugins();

// Fetches the catalog if the last one is older than `max_age` seconds. True
// when it says something new. Blocking; only on something the user does.
// FLO_PLUGIN_CATALOG_URL points to another one (also file://).
bool refresh_catalog(int max_age = 3600);

} // namespace flo::plugins
