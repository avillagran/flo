# The catalog of official plugins, made from their manifests so that the
# list in Flo and what is downloaded never disagree. In the order shown.
# tools/plugin-catalog.py reads this list too, for plugins/catalog.json.
set(FLO_PLUGIN_MANIFESTS
  plugins/gdrive/manifest.json.in
  plugins/cloud/providers/dropbox.json.in
  plugins/cloud/providers/onedrive.json.in
  plugins/cloud/providers/icloud.json.in
  plugins/cloud/providers/nextcloud.json.in
  plugins/cloud/providers/box.json.in
  plugins/cloud/providers/pcloud.json.in
  plugins/cloud/providers/mega.json.in
  plugins/cloud/providers/proton.json.in
  plugins/cloud/providers/s3.json.in
  plugins/cloud/providers/remotes.json.in
  plugins/vault/manifest.json.in
  plugins/phone/manifest.json.in
  plugins/localsend/manifest.json.in
  plugins/tailscale/manifest.json.in
  plugins/airdrop/manifest.json.in
  plugins/flux/manifest.json.in
  plugins/kdeconnect/manifest.json.in
  plugins/syncthing/manifest.json.in
  plugins/sshhosts/manifest.json.in
  plugins/timecapsule/manifest.json.in
  plugins/convert/manifest.json.in
  plugins/pdf/manifest.json.in
  plugins/privacy/manifest.json.in
  plugins/checksums/manifest.json.in
  plugins/git/manifest.json.in
  plugins/duplicates/manifest.json.in
  plugins/torrent/manifest.json.in
  plugins/wallpaper/manifest.json.in
)
set(catalog "")
foreach(manifest IN LISTS FLO_PLUGIN_MANIFESTS)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${manifest})
  file(READ ${manifest} text)
  foreach(key id name description icon group arch)
    string(JSON ${key} GET "${text}" ${key})
    string(REPLACE "\\" "\\\\" ${key} "${${key}}")
    string(REPLACE "\"" "\\\"" ${key} "${${key}}")
  endforeach()
  string(JSON os ERROR_VARIABLE none GET "${text}" os)
  # Where it stopped being a beta, if it did.
  string(JSON tested ERROR_VARIABLE none GET "${text}" tested)
  if(NOT none STREQUAL "NOTFOUND")
    set(tested "")
  endif()
  if(arch STREQUAL "native")
    set(native true)
  else()
    set(native false)
  endif()
  if(os STREQUAL "linux")
    set(linux_only true)
  else()
    set(linux_only false)
  endif()
  string(APPEND catalog
    "    {\"${id}\", \"${name}\", \"${description}\", \"${icon}\", \"${group}\", ${native}, ${linux_only}, \"${tested}\"},\n")
endforeach()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/plugin_catalog.inc
  CONTENT "const CatalogEntry kCatalog[] = {\n@catalog@};\n" @ONLY)
