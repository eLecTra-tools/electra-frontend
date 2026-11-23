// control.h - Command sources for scripting: script files, stdin and a local Unix socket
#ifndef ELECTRA_CONTROL_H
#define ELECTRA_CONTROL_H

#include <stdbool.h>

#define CONTROL_STDOUT (-1)   // reply destination for script files and stdin

void control_default_socket(char *out, int outlen);
bool control_listen(const char *path, char *err, int errlen);
bool control_add_script(const char *path, char *err, int errlen);   // "-" reads stdin
void control_poll(void);
bool control_next(char *line, int len, int *client);
void control_reply(int client, const char *line);
bool control_scripts_finished(void);   // a script was given and every line has been consumed
bool control_has_scripts(void);
void control_shutdown(void);

// Client mode: sends each command and prints the replies. Returns a process exit code.
int control_send(const char *path, int argc, char **argv);

#endif
