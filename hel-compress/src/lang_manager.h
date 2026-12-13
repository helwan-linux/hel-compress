#ifndef HELC_LANG_MANAGER_H
#define HELC_LANG_MANAGER_H

typedef enum { CMD_NONE = 0, CMD_COMPRESS, CMD_EXTRACT, CMD_LIST, CMD_TEST, CMD_HELP, CMD_VERSION, CMD_FORMATS, CMD_ADD, CMD_REMOVE, CMD_SPLIT, CMD_JOIN, CMD_PROTECT, CMD_REPAIR, CMD_MOVE, CMD_MKDIR, CMD_DOCTOR } command_t;

/* Maps a command word in any supported language (and the legacy v1 flags) to a command. */
command_t lm_command(const char *word);

#endif
