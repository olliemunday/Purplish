// The system's root certificates, a folder with one PEM file each, handed to curl in the two ways it has: the folder
// (CURLOPT_CAPATH, which Mbed TLS reads again for every new connection) and the certificates in memory
// (CURLOPT_CAINFO_BLOB, what plat/http.cpp does). curl is built without any certificate file or folder of its own, so
// a request can only succeed through what is given here.
//
//   certs_test <https url> <folder>...      the first folder that exists is used; a HEAD request to the URL each way,
//                                           and the cost of a new connection against a socket on 127.0.0.1
//
// It also links the core's copy of Mbed TLS (to time the two calls curl makes), which shows that it and the copy inside
// libcurl.a can be in one program.
#include <curl/curl.h>
#include <dirent.h>
#include <mbedtls/x509_crt.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// The certificates of the folder as one PEM text, without the text form Android writes after each of them.
static char* read_folder(const char* dir, size_t* size) {
    char *all = malloc(4 << 20), *one = malloc(1 << 20);
    size_t len = 0;
    DIR* d = opendir(dir);
    for (struct dirent* e; (e = readdir(d));) {
        char path[1024];
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        const size_t n = fread(one, 1, (1 << 20) - 1, f);
        fclose(f);
        one[n] = 0;
        const char* b = strstr(one, "-----BEGIN CERTIFICATE-----");
        const char* q = b ? strstr(b, "-----END CERTIFICATE-----") : NULL;
        if (!q || len + (size_t)(q - b) + 27 > (4 << 20)) continue;
        q += 25;
        memcpy(all + len, b, (size_t)(q - b));
        len += (size_t)(q - b);
        all[len++] = '\n';
    }
    closedir(d);
    free(one);
    all[len] = 0;
    *size = len;
    return all;
}

// A server that hangs up as soon as it is spoken to: what is left of a request to it is curl's preparation of the
// connection, the certificates above all.
static void* hang_up(void* arg) {
    const int l = (int)(long)arg;
    for (int c; (c = accept(l, NULL, NULL)) >= 0;) {
        char b[64];
        if (read(c, b, sizeof b) < 0) {}
        close(c);
    }
    return NULL;
}

// The certificates from the folder, or, with `pem`, from memory.
static CURL* handle(const char* url, const char* dir, const char* pem, size_t size) {
    CURL* h = curl_easy_init();
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "test-client");
    curl_easy_setopt(h, CURLOPT_CAINFO, NULL);
    curl_easy_setopt(h, CURLOPT_CAPATH, pem ? NULL : dir);
    if (pem) {
        struct curl_blob blob = {(void*)pem, size + 1, CURL_BLOB_NOCOPY};
        curl_easy_setopt(h, CURLOPT_CAINFO_BLOB, &blob);
    }
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 60L);
    return h;
}

static double connection_ms(int port, const char* dir, const char* pem, size_t size) {
    char url[64];
    snprintf(url, sizeof url, "https://127.0.0.1:%d/", port);
    const int runs = 10;
    const double start = now_ms();
    for (int i = 0; i < runs; i++) {
        CURL* h = handle(url, dir, pem, size);
        curl_easy_setopt(h, CURLOPT_PROXY, "");
        curl_easy_perform(h);
        curl_easy_cleanup(h);
    }
    return (now_ms() - start) / runs;
}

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
    double t0 = now_ms();
    const int failed = mbedtls_x509_crt_parse_path(&chain, dir);
    const double from_folder = now_ms() - t0;
    for (mbedtls_x509_crt* c = &chain; c && c->raw.p; c = c->next) parsed++;
    mbedtls_x509_crt_free(&chain);
    printf("%s: %d files, %d certificates read, %d not read, in %.1f ms\n", dir, files, parsed, failed, from_folder);

    size_t size = 0;
    t0 = now_ms();
    char* pem = read_folder(dir, &size);
    const double reading = now_ms() - t0;
    mbedtls_x509_crt_init(&chain);
    t0 = now_ms();
    const int failed_pem = mbedtls_x509_crt_parse(&chain, (const unsigned char*)pem, size + 1);
    const double from_memory = now_ms() - t0;
    int kept = 0;
    for (mbedtls_x509_crt* c = &chain; c && c->raw.p; c = c->next) kept++;
    mbedtls_x509_crt_free(&chain);
    printf("in memory: %zu bytes, read once in %.1f ms; %d certificates parsed, %d not, in %.1f ms\n", size, reading,
           kept, failed_pem, from_memory);
    if (!parsed || kept != parsed) {
        printf("FAIL: the two ways do not give the same certificates\n");
        return 1;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    const curl_version_info_data* v = curl_version_info(CURLVERSION_NOW);
    printf("curl %s, %s; built-in CA file: %s, folder: %s\n", v->version, v->ssl_version, v->cainfo ? v->cainfo : "none",
           v->capath ? v->capath : "none");
    struct sockaddr_in at = {0};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof at;
    const int l = socket(AF_INET, SOCK_STREAM, 0);
    pthread_t server;
    if (l < 0 || bind(l, (struct sockaddr*)&at, sizeof at) != 0 || listen(l, 8) != 0 ||
        getsockname(l, (struct sockaddr*)&at, &len) != 0 || pthread_create(&server, NULL, hang_up, (void*)(long)l) != 0) {
        printf("FAIL: no socket on 127.0.0.1\n");
        return 1;
    }
    const int port = ntohs(at.sin_port);
    connection_ms(port, dir, NULL, 0);   // once unmeasured, so that neither way pays for the first use of anything
    printf("a new connection, mean of 10: %.1f ms with the folder, %.1f ms with the certificates in memory\n",
           connection_ms(port, dir, NULL, 0), connection_ms(port, dir, pem, size));

    int bad = 0;
    for (int way = 0; way < 2; way++) {
        CURL* h = handle(argv[1], dir, way ? pem : NULL, size);
        char err[CURL_ERROR_SIZE] = "";
        curl_easy_setopt(h, CURLOPT_ERRORBUFFER, err);
        const CURLcode rc = curl_easy_perform(h);
        long status = 0, verify = -1;
        double total = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(h, CURLINFO_SSL_VERIFYRESULT, &verify);
        curl_easy_getinfo(h, CURLINFO_TOTAL_TIME, &total);
        curl_easy_cleanup(h);
        printf("%s %s, certificates %s: status %ld, verify result %ld, %.0f ms%s%s\n", rc == CURLE_OK ? "ok" : "FAIL",
               argv[1], way ? "in memory" : "from the folder", status, verify, total * 1000, *err ? ", " : "", err);
        bad |= rc != CURLE_OK;
    }
    curl_global_cleanup();
    return bad;
}
