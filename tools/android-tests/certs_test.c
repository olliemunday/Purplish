// The system's root certificates, read by curl's Mbed TLS from a folder (CURLOPT_CAPATH): the form an app has to
// hand the core. curl is built without any certificate file or folder of its own, so the request can only succeed
// through the folder given here.
//
//   certs_test <https url> <folder>...      the first folder that exists is used; one HEAD request to the URL
//
// It also links the core's copy of Mbed TLS (to count what that reads of the folder), which shows that it and the
// copy inside libcurl.a can be in one program.
#include <curl/curl.h>
#include <dirent.h>
#include <mbedtls/x509_crt.h>
#include <stdio.h>
#include <time.h>

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: certs_test <https url> <folder>...\n");
        return 2;
    }
    const char* dir = NULL;
    for (int i = 2; i < argc && !dir; i++) {
        DIR* d = opendir(argv[i]);
        if (d) {
            dir = argv[i];
            closedir(d);
        }
    }
    if (!dir) {
        printf("FAIL: none of the folders can be opened\n");
        return 1;
    }
    int files = 0, parsed = 0;
    DIR* d = opendir(dir);
    for (struct dirent* e; (e = readdir(d));) files += e->d_name[0] != '.';
    closedir(d);
    mbedtls_x509_crt chain;
    mbedtls_x509_crt_init(&chain);
    struct timespec a, b;   // curl reads the folder again for every new connection: how long that takes
    clock_gettime(CLOCK_MONOTONIC, &a);
    const int failed = mbedtls_x509_crt_parse_path(&chain, dir);
    clock_gettime(CLOCK_MONOTONIC, &b);
    for (mbedtls_x509_crt* c = &chain; c && c->raw.p; c = c->next) parsed++;
    mbedtls_x509_crt_free(&chain);
    printf("%s: %d files, %d certificates read, %d not read, in %.1f ms\n", dir, files, parsed, failed,
           (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);

    curl_global_init(CURL_GLOBAL_DEFAULT);
    const curl_version_info_data* v = curl_version_info(CURLVERSION_NOW);
    printf("curl %s, %s; built-in CA file: %s, folder: %s\n", v->version, v->ssl_version, v->cainfo ? v->cainfo : "none",
           v->capath ? v->capath : "none");
    CURL* h = curl_easy_init();
    char err[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(h, CURLOPT_URL, argv[1]);
    curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "test-client");
    curl_easy_setopt(h, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(h, CURLOPT_CAPATH, dir);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, err);
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 60L);
    const CURLcode rc = curl_easy_perform(h);
    long status = 0, verify = -1;
    double total = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(h, CURLINFO_SSL_VERIFYRESULT, &verify);
    curl_easy_getinfo(h, CURLINFO_TOTAL_TIME, &total);
    curl_easy_cleanup(h);
    curl_global_cleanup();
    printf("%s %s: status %ld, verify result %ld, %.0f ms%s%s\n", rc == CURLE_OK ? "ok" : "FAIL", argv[1], status,
           verify, total * 1000, *err ? ", " : "", err);
    return rc == CURLE_OK ? 0 : 1;
}
