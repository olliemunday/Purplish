// Catalog for apptapp_test: the zips are the five short texts the test serves in place of the Internet Archive.
static const char kCatalogInfo[] = "Test packages <&>.";
#define APPTAPP_TEST_PKG(sha, n, name) \
    {sha, n, "https://web.archive.org/web/2007id_/http://example.test/" name ".zip", \
     "<key>bundleIdentifier</key><string>test." name "</string><key>name</key><string>" name "</string>"}
static const std::vector<CatPkg> kCatalog = {
    APPTAPP_TEST_PKG("59e6dfeed45b0607dadc3f4db81063b1037eb26467c8313d3abf891e03e2307c", 16, "good"),
    APPTAPP_TEST_PKG("a603b0e15e8b7a203454166871a5a326500d74524fe855af588b77653f1724cb", 17, "wrong"),
    APPTAPP_TEST_PKG("861d4a56990b987b88230f5d107183af1f24b1fa58084a6930ce6f074f038d36", 16, "gone"),
    APPTAPP_TEST_PKG("886a5a4c4b23bd803dcbd7abfd41e4279bf35c3a5fcc20ac98bb57eb24222a40", 17, "flaky"),
    APPTAPP_TEST_PKG("514f5426b98039c6a2c1608c3bf3d0675be08f93072fee00b50defed9d7939db", 18, "cached"),
};
#undef APPTAPP_TEST_PKG
