#ifndef HELC_LANG_MANAGER_H
#define HELC_LANG_MANAGER_H

typedef enum { CMD_NONE = 0, CMD_COMPRESS, CMD_EXTRACT, CMD_LIST, CMD_TEST, CMD_HELP, CMD_VERSION, CMD_FORMATS } command_t;

/* Maps a command word in any supported language (and the legacy v1 flags) to a command. */
command_t lm_command(const char *word);

#endif
