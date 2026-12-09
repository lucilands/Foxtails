#include "http.h"
#include <pthread.h>
#include <server.h>
#include <clog.h>
#include <cpool.h>

#include <sys/socket.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <arpa/inet.h>
#include <sys/un.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//TODO: Move this into a config
#define MINIMUM_STALE_TIME 5
#define MAX_RECV_SHUTDOWN (64 * 1024)

bool int_stack_push(int_stack_t *stack, int value) {
    if (stack->head >= stack->capacity) {
        clog(CLOG_ERROR, "Free list overflow: attempted to push past capacity %u", stack->capacity);
        return false;
    }
    stack->data[stack->head++] = value;
    return true;
}

int int_stack_pop(int_stack_t *stack) {
    if (stack->head == 0) {
        clog(CLOG_DEBUG, "Free list exhausted: no free client slots available");
        return -1;
    }
    return stack->data[--stack->head];
}

static server_t server_init_common(int max_connections, int num_workers, socket_t sock) {
    server_t server = {0};

    clog(CLOG_INFO, "Starting worker pool with %i worker threads", num_workers);
    server.workers = worker_pool_init(num_workers);

    server.socket = sock;

    cpool_align(__alignof__(client_t));
    server.clients = pcalloc(max_connections, sizeof(client_t));
    if (!server.clients) {
        clog(CLOG_FATAL, "Failed to allocate memory for %i clients", max_connections);
        exit(1);
    }

    server.epoll_instance = epoll_create1(0);
    if (server.epoll_instance < 0) {
        clog(CLOG_FATAL, "Failed to create epoll instance: %s", strerror(errno));
        exit(1);
    }
    clog(CLOG_TRACE, "Created epoll instance (fd=%i)", server.epoll_instance);

    struct epoll_event listen_event = {
        .events = EPOLLIN,
        .data = {.ptr = NULL}
    };
    if (epoll_ctl(server.epoll_instance, EPOLL_CTL_ADD, server.socket.fd, &listen_event)) {
        clog(CLOG_FATAL, "Failed to register listening socket with epoll: %s", strerror(errno));
        exit(1);
    }
    clog(CLOG_TRACE, "Registered listening socket with epoll");

    cpool_align(__alignof__(int));
    server.free_list.data = pcalloc(max_connections, sizeof(int));
    if (!server.free_list.data) {
        clog(CLOG_FATAL, "Failed to allocate memory for %i clients", max_connections);
        exit(1);
    }
    server.free_list.capacity = max_connections;
    for (int i = max_connections-1; i >= 0; i--) {
        if (!int_stack_push(&server.free_list, i)) {
            clog(CLOG_FATAL, "Failed to initialize client free list");
            exit(1);
        }
    }
    clog(CLOG_TRACE, "Initialized client free list with %i slots", max_connections);

    pthread_mutex_init(&server.free_list.lock, NULL);

    return server;
}

server_t server_init_http(int max_connections, int num_workers, int port) {
    socket_t sock = socket_create_http(port);
    clog(CLOG_TRACE, "Created socket on port %i", port);
    return server_init_common(max_connections, num_workers, sock);
}

server_t server_init_unix(int max_connections, int num_workers, char *path) {
    socket_t sock = socket_create_unix(path);
    clog(CLOG_TRACE, "Created socket on path %s", path);
    return server_init_common(max_connections, num_workers, sock);
}

void server_append_client(server_t *server, socket_t client) {
    pthread_mutex_lock(&server->free_list.lock);
    int free_idx = int_stack_pop(&server->free_list);
    if (free_idx < 0) {
        client_t *oldest_client = NULL;
        time_t now = time(NULL);
        time_t oldest_last_recv = now;
        for (size_t i = 0; i < server->free_list.capacity; i++) {
            client_t *c = &server->clients[i];
            if (c->in_flight || !c->is_alive) continue;
            if (c->last_recv < oldest_last_recv) oldest_last_recv = c->last_recv;
            if (now - c->last_recv < MINIMUM_STALE_TIME) continue;

            if (oldest_client == NULL) {
                oldest_client = c;
                continue;
            }
            if (c->last_recv < oldest_client->last_recv) oldest_client = c;
        }
        if (oldest_client) {
            if (epoll_ctl(server->epoll_instance, EPOLL_CTL_DEL, oldest_client->socket.fd, NULL)) {
                clog(CLOG_WARNING, "Failed to unregister fd=%d from epoll: %s", oldest_client->socket.fd, strerror(errno));
            }
            close(oldest_client->socket.fd);
            free(oldest_client->socket.address);
            clog(CLOG_DEBUG, "Evicting oldest client. fd=%d from slot %d", oldest_client->socket.fd, oldest_client->idx);
            server->clients[oldest_client->idx].is_alive = false;
            free_idx = oldest_client->idx;
        }
        else {
            time_t retry_in = oldest_last_recv + MINIMUM_STALE_TIME - time(NULL);
            if (retry_in < 1) retry_in = 1;
            char retry_buf[32];
            snprintf(retry_buf, sizeof(retry_buf), "%lld", (long long)retry_in);

            http_t resp = (http_t) {
                .code = 503,
                .reason = "Service Unavailable",
                .body = "Service Unavailable",
                .body_len = sizeof("Service Unavailable") - 1,
                .headers = { .items = {{"Content-Type", "text/plain"}, {"Connection", "close"}}, .len = 2 },
            };
            http_set_header(&resp, "Retry-After", retry_buf);
            http_send_response(client.fd, resp, 0);
    
            shutdown(client.fd, SHUT_WR);

            char buf[1024];
            size_t drained = 0;
            ssize_t n;
            while (drained < MAX_RECV_SHUTDOWN &&
                   (n = recv(client.fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
                drained += (size_t)n;
            }
            close(client.fd);
            free(client.address);
            clog(CLOG_DEBUG, "Client pool exhausted (capacity=%u); rejecting fd=%d with 503 (Retry-After: %llds)",
                 server->free_list.capacity, client.fd, (long long)retry_in);
            pthread_mutex_unlock(&server->free_list.lock);
            return;
        }
    }

    server->clients[free_idx] = (client_t) {
        .socket = client,
        .last_recv = time(NULL),
        .serv = server,
        .idx = free_idx,
        .iter_created = server->loop_count
    };
    if (!inet_ntop(AF_INET, &((struct sockaddr_in*)client.address)->sin_addr, server->clients[free_idx].ip_addr, sizeof(server->clients[free_idx].ip_addr))) {
        clog(CLOG_WARNING, "Failed to format client address for fd=%d: %s", client.fd, strerror(errno));
        server->clients[free_idx].ip_addr[0] = '\0';
    }

    struct epoll_event event = {
        .events = EPOLLIN | EPOLLONESHOT,
        .data = {.ptr = &server->clients[free_idx]}
    };
    int result = epoll_ctl(server->epoll_instance, EPOLL_CTL_ADD, client.fd, &event);
    if (result) {
        close(client.fd);
        free(client.address);
        int_stack_push(&server->free_list, free_idx);
        clog(CLOG_WARNING, "Failed to register fd=%d with epoll: %s. Client will be ignored", client.fd, strerror(errno));
        pthread_mutex_unlock(&server->free_list.lock);
        return;
    }
    server->clients[free_idx].is_alive = true;
    clog(CLOG_DEBUG, "Accepted client fd=%d (%s) into slot %d", client.fd, server->clients[free_idx].ip_addr, free_idx);
    pthread_mutex_unlock(&server->free_list.lock);
}

void server_remove_client(server_t *server, client_t client) {
    pthread_mutex_lock(&server->free_list.lock);
    if (epoll_ctl(server->epoll_instance, EPOLL_CTL_DEL, client.socket.fd, NULL)) {
        clog(CLOG_WARNING, "Failed to unregister fd=%d from epoll: %s", client.socket.fd, strerror(errno));
    }
    int_stack_push(&server->free_list, client.idx);
    close(client.socket.fd);
    free(client.socket.address);
    clog(CLOG_DEBUG, "Removed client fd=%d from slot %d", client.socket.fd, client.idx);
    server->clients[client.idx].is_alive = false;
    pthread_mutex_unlock(&server->free_list.lock);
}

void server_delete(server_t server) {
    clog(CLOG_INFO, "Shutting down server");

    worker_pool_delete(server.workers);

    for (unsigned int i = 0; i < server.free_list.capacity; i++) {
        if (!server.clients[i].is_alive) continue;
        close(server.clients[i].socket.fd);
        free(server.clients[i].socket.address);
    }

    pthread_mutex_destroy(&server.free_list.lock);
    close(server.socket.fd);
    close(server.epoll_instance);

    if (server.socket.address->sa_family == AF_UNIX) {
        unlink(((struct sockaddr_un*)server.socket.address)->sun_path);
    }
    clog(CLOG_INFO, "Server shut down");
}
