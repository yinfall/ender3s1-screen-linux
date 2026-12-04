#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <stddef.h>

int web_server_start(const char *photos_dir, int port);
void web_server_stop(void);
int web_server_is_running(void);

/* Consumes pending notification flags from HTTP handlers (thread-safe) */
int web_server_take_dirty(void);
int web_server_take_show_request(char *out_path, size_t out_sz);
int web_server_get_upload_count(void);

#endif /* WEB_SERVER_H */
