#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sockets.h>
#include <sys/un.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>

#include <clog.h>

#include "foxctl.h"




const struct {char *name; int id; bool needs_reply;} foxctl_commands[] = {
    {"SHUTDOWN", FOXCTL_STOP, false},
    {"RELOAD", FOXCTL_RELOAD, false},
    {"RESTART", FOXCTL_RESTART, false},
};

socket_t foxctl_socket = {.fd = -1};
socket_t client = {.fd = -1};
char foxctl_buf[1024];

static void foxctl_close_client(void) {
    if (client.fd == -1) return;

    close(client.fd);
    free(client.address);
    client.address = NULL;
    client.fd = -1;
    clog(CLOG_DEBUG, "Connection to foxctl client closed");
}

void foxctl_start(const char *restrict path) {
    foxctl_socket = socket_create_unix((char*)path);
    listen(foxctl_socket.fd, 10);
}

void foxctl_send(const char *data) {
    if (client.fd == -1) {
        clog(CLOG_WARNING, "Attempted to send data on empty client");
        return;
    }

    size_t len = strlen(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(client.fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            clog(CLOG_WARNING, "Foxctl: send failed: %s", strerror(errno));
            break;
        }
        sent += (size_t)n;
    }

    foxctl_close_client();
}

int foxctl_fetch_cmd(int timeout) {
    if (foxctl_socket.fd < 0) return FOXCTL_NONE;
    struct pollfd pfd;
    pfd.fd = foxctl_socket.fd;
    pfd.events = POLLIN;

    int ready = poll(&pfd, 1, timeout);

    if (ready < 0) {
        return FOXCTL_NONE; // Error
    } else if (ready == 0) {
        return FOXCTL_NONE; // Timeout
    }

    if (client.fd != -1) {
        clog(CLOG_WARNING, "No reply sent to previous foxctl connection");
        foxctl_close_client();
    }

    int ret = FOXCTL_NONE;
    socket_accept(foxctl_socket, &client);
    clog(CLOG_TRACE, "Received connection through foxctl socket");

    memset(foxctl_buf, 0, 1024);

    recv(client.fd, foxctl_buf, 1024, 0);
    clog(CLOG_DEBUG, "Foxctl: recv %s", foxctl_buf);

    for (size_t i = 0; i < sizeof(foxctl_commands) / sizeof(foxctl_commands[0]); i++) {
        if (strcmp(foxctl_buf, foxctl_commands[i].name) == 0) {
            ret = foxctl_commands[i].id;
            if (!foxctl_commands[i].needs_reply) {
                foxctl_close_client();
                return ret;
            }
            else {
                return ret;
            }
        }
    }

    foxctl_close_client();
    return ret;
}

void foxctl_send_int(int data) {
    char buf[12]; // INT_MIN is 11 chars + NUL
    snprintf(buf, sizeof(buf), "%d", data);
    foxctl_send(buf);
}

void foxctl_stop() {
    foxctl_close_client();

    close(foxctl_socket.fd);
    unlink(((struct sockaddr_un*)foxctl_socket.address)->sun_path);
}
