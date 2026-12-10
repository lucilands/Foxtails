#ifndef __FOXCTL_H
#define __FOXCTL_H

enum {
    FOXCTL_NONE = 0,
    FOXCTL_STOP,
    FOXCTL_RELOAD,
    FOXCTL_RESTART,
};

void foxctl_start(const char *restrict path);
int foxctl_fetch_cmd(int timeout);
void foxctl_stop();
void foxctl_send(const char *data);
void foxctl_send_int(int data);

#endif //__FOXCTL_H
