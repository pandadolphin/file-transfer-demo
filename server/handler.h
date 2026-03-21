/*
 * handler.h — Per-connection request handler for fservd
 */

#ifndef HANDLER_H
#define HANDLER_H

/*
 * Handle one client connection: read request, serve file, close.
 * This function is the entry point for each worker thread.
 *
 * client_fd: connected socket (handler will NOT close it — caller does)
 * serve_dir: directory containing files available for transfer
 */
void handle_client(int client_fd, const char *serve_dir);

#endif /* HANDLER_H */
