#include <routing.h>
#include <server.h>
#include <signal.h>
#include <sys/epoll.h>
#include <workers.h>
#include <sockets.h>
#include <http.h>
#include <config.h>

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "foxctl.h"
#include "foxtails.h"

#define CLOG_IMPLEMENTATION
#include <clog.h>

#define CPOOL_IMPLEMENTATION
#include <cpool.h>



struct foxtails_config config = {0};
static bool running = true;
static bool restart = false;

void sigint(int _) {(void)_;running = false;}

void load_config() {
    config_delete(config.file);
    routes_delete(config.routes);

    config.file = config_parse("foxtails.conf");
    clog_muted_level = config_get_int(config.file, "server", "log-level");

    clog(CLOG_DEBUG, "Loading config from foxtails.conf");

    char *log_file_path = config_get(config.file, "server", "log-file");
    if (log_file_path) {
        config.server_log_fp = fopen(log_file_path, "w");
        if (!config.server_log_fp) {
            clog(CLOG_ERROR, "Failed to open log-file '%s': %s (logging to stdout instead)",
                 log_file_path, strerror(errno));
        } else {
            setvbuf(config.server_log_fp, NULL, _IOLBF, BUFSIZ);
            clog_set_output(config.server_log_fp);
            workers_set_log_output(config.server_log_fp);
            clog(CLOG_INFO, "Logging to %s", log_file_path);
        }
    }

    config.backend_timeout = config_get_int(config.file, "backends", "timeout");
    if (!config.backend_timeout) config.backend_timeout = 5;
    clog(CLOG_DEBUG, "Backend timeout: %ds", config.backend_timeout);

    config.request_timeout = config_get_int(config.file, "server", "request-timeout");
    if (!config.request_timeout) config.request_timeout = 10;
    clog(CLOG_DEBUG, "Request timeout: %ds", config.request_timeout);

    config.keep_alive_timeout = config_get_int(config.file, "server", "keep-alive-timeout");
    if (!config.keep_alive_timeout) config.keep_alive_timeout = 75;
    clog(CLOG_DEBUG, "Keep-alive timeout: %ds", config.keep_alive_timeout);

    config.routes = routes_parse("routes.conf");
}

int main(int argc, char *argv[]) {
    (void)argc;
    cpool_t mempool = cpool_init(4096);
    signal(SIGINT, sigint);
    clog_set_fmt("[Foxtails] " CLOG_PRETTY_FMT);

    load_config();

    int num_workers = config_get_int(config.file, "server", "num-workers");
    if (!num_workers) num_workers = 8;

    int max_connections = config_get_int(config.file, "server", "max-connections");
    if (!max_connections) max_connections = 512;

    char *unix_path = config_get(config.file, "server", "path");
    int port = config_get_int(config.file, "server", "port");
    server_t server = {0};
    if (!unix_path) server = server_init_http(max_connections, num_workers, port ? port : 8080);
    else server = server_init_unix(max_connections, num_workers, unix_path);

    char *foxctl_path = config_get(config.file, "server", "foxctl-path");
    if (!foxctl_path) {
        clog(CLOG_WARNING, "foxctl_path not set, foxctl will not be available");
    }
    else {
        foxctl_start(foxctl_path);
    }

    socket_listen(server.socket, server.workers);
    clog(CLOG_INFO, "Foxtails listening on *:%i", port);

    struct epoll_event events[32] = {0};
    const int maxevents = 32;

    time_t last_idle_scan = 0;

    while (running) {
        int num_events = epoll_wait(server.epoll_instance, events, maxevents, 1000);
        int foxctl_cmd = foxctl_fetch_cmd(10);
        server.loop_count++;
        switch (foxctl_cmd) {
            case FOXCTL_NONE: break;
            case FOXCTL_STOP: running = false; break;
            case FOXCTL_RELOAD: load_config(); break;
            case FOXCTL_RESTART: running = false; restart = true; break;
            default: break;
        }

        if (num_events < 0) {
            if (errno == EINTR) continue;
            clog(CLOG_ERROR, "epoll_wait failed: %s", strerror(errno));
            continue;
        }

        if (time(NULL) != last_idle_scan) {
            last_idle_scan = time(NULL);
            for (int i = 0; i < max_connections; i++) {
                pthread_mutex_lock(&server.free_list.lock);
                client_t snapshot = server.clients[i];
                pthread_mutex_unlock(&server.free_list.lock);

                if (!snapshot.is_alive || snapshot.in_flight) continue;

                time_t idle = time(NULL) - snapshot.last_recv;
                if (idle >= config.keep_alive_timeout) {
                    clog(CLOG_DEBUG, "Client fd=%d (slot %d) idle for %lds (limit %ds); closing",
                            snapshot.socket.fd, i, (long)idle, config.keep_alive_timeout);
                    server_remove_client(&server, snapshot);
                    continue;
                }
            }
        }

        for (int i = 0; i < num_events; i++) {
            if (events[i].data.ptr) {
                client_t *client = events[i].data.ptr;
                if (client->iter_created == server.loop_count ||
                        !client->is_alive) continue;
                clog(CLOG_DEBUG, "Data ready on fd=%d (slot %d). Dispatching to worker", client->socket.fd, client->idx);
                pthread_mutex_lock(&server.free_list.lock);
                client->in_flight = true;
                pthread_mutex_unlock(&server.free_list.lock);
                dispatch_client(&server.workers, client);
            } else {
                socket_t client;
                while (socket_accept(server.socket, &client)) {
                    server_append_client(&server, client);
                }
            }
        }
    }

    foxctl_stop();
    server_delete(server);
    config_delete(config.file);
    cpool_uninit(mempool);
    routes_delete(config.routes);
    if (config.server_log_fp) fclose(config.server_log_fp);
    if (restart) {
        clog(CLOG_INFO, "Restarting");
        execv(argv[0], argv);
        clog(CLOG_FATAL, "execv failed: %s", strerror(errno));
        return 1;
    }
    return 0;
}
