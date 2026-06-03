#ifndef HANDLER_H
#define HANDLER_H

/* per-connection thread argument */
typedef struct {
    int client_fd;
} HandlerArg;

/* client handler thread — one per accepted connection */
void *handler_thread(void *arg);

#endif /* HANDLER_H */
