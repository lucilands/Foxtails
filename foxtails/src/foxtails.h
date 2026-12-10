#ifndef __FOXTAILS_H
#define __FOXTAILS_H
#include <config.h>
#include <routing.h>
#include <stdio.h>

struct foxtails_config {
    config_t file;
    route_table_t routes;
    int backend_timeout;
    int request_timeout;
    int keep_alive_timeout;
    FILE *server_log_fp;
};

#endif //__FOXTAILS_H
