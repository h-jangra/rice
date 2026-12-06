#include "rice.h"

#include <stdio.h>
#include <string.h>

static int cmd_help(int argc, char **argv, int full)
{
	if (argc == 0) {
		if (full)
			ui_print_full_help();
		else
			ui_print_main_help();
		return RICE_OK;
	}
	if (argc > 1)
		return ui_err_usage("rice help [command]");
	return ui_print_cmd_help(argv[0]);
}

static int cmd_version(int argc, char **argv)
{
	(void)argv;
	if (argc != 0)
		return ui_err_usage("rice version");
	printf("rice %s\n", RICE_VERSION);
	return RICE_OK;
}

static const struct {
	const char *alias;
	const char *name;
	int (*fn)(int argc, char **argv);
} commands[] = {
	{"init", "init", cmd_init},
	{"a", "add", cmd_add},
	{"rm", "remove", cmd_remove},
	{"ls", "list", cmd_list},
	{"st", "status", cmd_status},
	{"d", "diff", cmd_diff},
	{"p", "push", cmd_push},
	{"pl", "pull", cmd_pull},
	{"sw", "switch", cmd_switch},
	{"br", "branches", cmd_branches},
	{"dis", "discard", cmd_discard},
	{"rs", "restore", cmd_restore},
	{"doctor", "doctor", cmd_doctor},
	{"i", "install", cmd_install},
	{"bin", "bin", cmd_bin},
	{NULL, NULL, NULL}
};

int main(int argc, char **argv)
{
	if (argc < 2) {
		ui_print_main_help();
		return RICE_ERR_ARGS;
	}

	const char *cmd = argv[1];
	if (strcmp(cmd, "help") == 0)
		return cmd_help(argc - 2, argv + 2, 1);
	if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0)
		return cmd_help(argc - 2, argv + 2, 0);
	if (strcmp(cmd, "version") == 0 || strcmp(cmd, "-V") == 0 || strcmp(cmd, "--version") == 0)
		return cmd_version(argc - 2, argv + 2);

	for (size_t i = 0; commands[i].name != NULL; i++) {
		if (strcmp(cmd, commands[i].name) == 0 || strcmp(cmd, commands[i].alias) == 0) {
			for (int a = 2; a < argc; a++) {
				if (strcmp(argv[a], "-h") == 0 || strcmp(argv[a], "--help") == 0)
					return ui_print_cmd_help(commands[i].name);
			}
			return commands[i].fn(argc - 2, argv + 2);
		}
	}

	ui_err("unknown command '%s'", cmd);
	return RICE_ERR_ARGS;
}
