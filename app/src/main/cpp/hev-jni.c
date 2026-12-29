#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <string.h>

#include "byedpi/error.h"
#include "dns_pump.h"

static pthread_once_t tunnel_once = PTHREAD_ONCE_INIT;
static int (*tunnel_main)(const unsigned char *, unsigned int, int);
static void (*tunnel_quit)(void);

static void load_tunnel(void) {
    void *library = dlopen("libhev-socks5-tunnel.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        LOG(LOG_S, "failed to load tunnel: %s", dlerror());
        return;
    }

    tunnel_main = (int (*)(const unsigned char *, unsigned int, int)) dlsym(library, "hev_socks5_tunnel_main_from_str");
    tunnel_quit = (void (*)(void)) dlsym(library, "hev_socks5_tunnel_quit");
}

JNIEXPORT jint JNICALL
Java_io_github_romanvht_byedpi_core_TProxyService_startTunnel(JNIEnv *env, __attribute__((unused)) jobject thiz, jstring config, jint fd) {
    pthread_once(&tunnel_once, load_tunnel);
    if (!tunnel_main || !tunnel_quit) {
        LOG(LOG_S, "tunnel entry points unavailable");
        return -1;
    }

    const char *config_str = (*env)->GetStringUTFChars(env, config, NULL);
    if (!config_str) {
        return -1;
    }
    unsigned int config_len = (unsigned int) (*env)->GetStringUTFLength(env, config);
    int result = tunnel_main((const unsigned char *) config_str, config_len, fd);
    (*env)->ReleaseStringUTFChars(env, config, config_str);
    return result;
}

JNIEXPORT void JNICALL
Java_io_github_romanvht_byedpi_core_TProxyService_stopTunnel(__attribute__((unused)) JNIEnv *env, __attribute__((unused)) jobject thiz) {
    pthread_once(&tunnel_once, load_tunnel);
    if (tunnel_quit) {
        tunnel_quit();
    }
}

JNIEXPORT jint JNICALL
Java_io_github_romanvht_byedpi_core_TProxyService_startDnsPump(JNIEnv *env, __attribute__((unused)) jobject thiz, jint fd, jstring address, jint port, jboolean logging, jstring log_path) {
    const char *address_str = (*env)->GetStringUTFChars(env, address, NULL);
    if (!address_str) {
        return -1;
    }

    struct dns_pump_config config;
    memset(&config, 0, sizeof(config));
    strncpy(config.resolver_address, address_str, sizeof(config.resolver_address) - 1);
    config.resolver_port = (int) port;
    config.logging = logging ? 1 : 0;
    if (logging) {
        const char *log_path_str = (*env)->GetStringUTFChars(env, log_path, NULL);
        if (log_path_str) {
            strncpy(config.log_path, log_path_str, sizeof(config.log_path) - 1);
            (*env)->ReleaseStringUTFChars(env, log_path, log_path_str);
        }
    }

    int tunnel_fd = -1;
    int result = dns_pump_start((int) fd, &config, &tunnel_fd);

    (*env)->ReleaseStringUTFChars(env, address, address_str);

    if (result < 0) {
        return -1;
    }

    return (jint) tunnel_fd;
}

JNIEXPORT void JNICALL
Java_io_github_romanvht_byedpi_core_TProxyService_stopDnsPump(__attribute__((unused)) JNIEnv *env, __attribute__((unused)) jobject thiz) {
    dns_pump_stop();
}
