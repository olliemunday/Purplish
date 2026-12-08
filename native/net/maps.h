#pragma once
// Stand-in for the iOS 6 Maps resource manifest and tiles. geod (GeoServices-497.18.5) loads its tile
// manifest from http://gspa21.ls.apple.com/config/prod-resources-<hidpi>-20 (GEOVoltaireResourceManifestURL
// in networkDefaults-5.plist): that host is NXDOMAIN now, and Apple's tile hosts answer 403 without an
// auth token, so Maps shows only the empty grid. Its DNS answer is rewritten to the Weather stand-in's
// address (weather.h, same server: /config/ and /tile come here). maps.mm answers with a GEOResources
// protobuf that lists only raster tile sets (RASTER_STANDARD, RASTER_HYBRID, RASTER_SATELLITE), whose
// base URL is this server's /tile, and proxies each tile from Esri's keyless ArcGIS Online tiles
// (World_Street_Map, World_Imagery, Reference/World_Boundaries_and_Places). Where Esri has no tile at the
// asked zoom (deep zoom, sparse areas) the nearest ancestor tile is scaled up. Search, completions and
// reverse geocoding (.arpc protobuf POSTs, sent here by com.apple.GEO URL overrides from kern/seed.cpp)
// are answered from Photon (photon.komoot.io, OpenStreetMap, keyless) by places.mm. Directions are not.
//   PURPLISH_MAPS=0 (Mac: IOSUSER_MAPS=0)   off: the host stays NXDOMAIN
//   PURPLISH_MAPS_STANDARD_URL / _SATELLITE_URL / _HYBRID_URL   tile URL templates ({z} {x} {y})
#include <string>

namespace net::maps {
struct Reply { int status = 404; std::string type, body; };
// Reply for one request on the manifest host: GET target (path + query), or a .arpc POST with its body.
Reply answer(const std::string& target, const std::string& body = {});
// One GeoServices .arpc POST (search, completions, geocoding; places.mm). Always status 200.
Reply arpc(const std::string& path, const std::string& body);
}  // namespace net::maps
