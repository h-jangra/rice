#define _POSIX_C_SOURCE 200809L
#include "rice.h"
#include "ui.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int ensure_dir(const char *path)
{
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		perror(path);
		return 1;
	}
	return 0;
}

static void fputs_roff(FILE *f, const char *s)
{
	for (; *s; s++) {
		if (*s == '\\')
			fputs("\\\\", f);
		else if (*s == '-')
			fputs("\\-", f);
		else
			fputc(*s, f);
	}
}

static const char *group_title(enum cmd_group g)
{
	switch (g) {
	case CMD_GROUP_DOTFILES:   return "Repository";
	case CMD_GROUP_INSTALLERS: return "Installation";
	case CMD_GROUP_UTILITY:    return "Utilities";
	}
	return "Commands";
}

static int gen_man_page(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f) {
		perror(path);
		return 1;
	}

	fprintf(f, ".TH RICE 1 \"2026-12-06\" \"rice %s\" \"User Commands\"\n", RICE_VERSION);
	fprintf(f,
	        ".SH NAME\n"
	        "rice \\- minimal dotfile, file, and binary manager\n"
	        ".SH SYNOPSIS\n"
	        ".B rice\n"
	        "\\fIcommand\\fR [\\fIargs\\fR]\n"
	        ".br\n"
	        ".B rice\n"
	        "[\\fB\\-h\\fR | \\fB\\-\\-help\\fR] [\\fB\\-V\\fR | \\fB\\-\\-version\\fR]\n"
	        ".SH DESCRIPTION\n"
	        ".B rice\n"
	        "manages dotfiles in a bare Git repository at \\fI~/.rice\\fR, installs\n"
	        "files and archives from local paths, GitHub/GitLab/Codeberg URLs, or\n"
	        "tracked dotfiles, and installs prebuilt binaries into \\fI~/.local/bin\\fR.\n"
	        ".SH OPTIONS\n"
	        ".TP\n"
	        ".BR \\-h \", \" \\-\\-help\n"
	        "Show compact help (\\fB\\-h\\fR) or full command overview (\\fB\\-\\-help\\fR).\n"
	        ".TP\n"
	        ".BR \\-V \", \" \\-\\-version\n"
	        "Print the rice version and exit.\n"
	        ".SH COMMANDS\n");

	enum cmd_group groups[] = {CMD_GROUP_DOTFILES, CMD_GROUP_INSTALLERS, CMD_GROUP_UTILITY};
	for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
		fprintf(f, ".SS %s\n", group_title(groups[g]));
		for (size_t i = 0; i < N_COMMANDS; i++) {
			const struct rice_command_help *c = &COMMANDS[i];
			if (c->group != groups[g])
				continue;
			fprintf(f, ".TP\n.B rice ");
			fputs_roff(f, c->top_usage);
			if (c->alias) {
				fprintf(f, " \\fR(alias: \\fB");
				fputs_roff(f, c->alias);
				fprintf(f, "\\fR)");
			}
			fputc('\n', f);
			if (c->description) {
				for (const char *p = c->description; *p; p++) {
					if (*p == '\n')
						fputc(' ', f);
					else if (*p == '\\')
						fputs("\\\\", f);
					else if (*p == '-')
						fputs("\\-", f);
					else
						fputc(*p, f);
				}
				fputc('\n', f);
			}
			for (size_t a = 0; a < c->n_args; a++) {
				fprintf(f, ".RS\n.TP\n.I ");
				fputs_roff(f, c->args[a].key);
				fputc('\n', f);
				fputs_roff(f, c->args[a].desc);
				fprintf(f, "\n.RE\n");
			}
			for (size_t o = 0; o < c->n_options; o++) {
				fprintf(f, ".RS\n.TP\n.B ");
				fputs_roff(f, c->options[o].key);
				fputc('\n', f);
				fputs_roff(f, c->options[o].desc);
				fprintf(f, "\n.RE\n");
			}
		}
	}

	fprintf(f, ".SH EXAMPLES\n");
	for (size_t i = 0; i < N_COMMANDS; i++) {
		const struct rice_command_help *c = &COMMANDS[i];
		for (size_t e = 0; e < c->n_examples; e++) {
			fprintf(f, ".TP\n.B ");
			fputs_roff(f, c->examples[e]);
			fputc('\n', f);
			fputs_roff(f, c->summary);
			fputc('\n', f);
		}
	}

	fprintf(f,
	        ".SH FILES\n"
	        ".TP\n"
	        ".I ~/.rice\n"
	        "Bare Git repository storing tracked dotfiles.\n"
	        ".TP\n"
	        ".I ~/.local/bin\n"
	        "Default installation directory for binaries managed by \\fBrice bin\\fR.\n"
	        ".TP\n"
	        ".I ~/.local/share/rice/bins/\n"
	        "Manifests for binaries installed by \\fBrice bin\\fR.\n"
	        ".SH AUTHOR\n"
	        "Himanshu\n"
	        ".SH SEE ALSO\n"
	        ".BR git (1),\n"
	        ".BR curl (1),\n"
	        ".BR tar (1)\n");

	fclose(f);
	return 0;
}

static void print_cmd_opts_space(FILE *f, const struct rice_command_help *c)
{
	for (size_t o = 0; o < c->n_options; o++) {
		const char *p = c->options[o].key;
		while (*p) {
			if (*p == ',' || *p == ' ') {
				while (*p == ',' || *p == ' ')
					p++;
				if (*p == '<') {
					while (*p && *p != '>')
						p++;
					if (*p == '>')
						p++;
					continue;
				}
				if (*p == '-')
					fputc(' ', f);
				continue;
			}
			fputc(*p++, f);
		}
		fputc(' ', f);
	}
	fputs("-h --help", f);
}

static int gen_bash(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f) {
		perror(path);
		return 1;
	}

	fprintf(f,
	        "# Bash completion for rice\n"
	        "_rice() {\n"
	        "    local cur prev cmd\n"
	        "    cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
	        "    prev=\"${COMP_WORDS[COMP_CWORD-1]}\"\n"
	        "    local all_cmds=\"");
	for (size_t i = 0; i < N_COMMANDS; i++) {
		fprintf(f, "%s%s", i ? " " : "", COMMANDS[i].name);
		if (COMMANDS[i].alias)
			fprintf(f, " %s", COMMANDS[i].alias);
	}
	fprintf(f,
	        "\"\n\n"
	        "    if [[ $COMP_CWORD -eq 1 ]]; then\n"
	        "        COMPREPLY=($(compgen -W \"$all_cmds -h --help -V --version\" -- \"$cur\"))\n"
	        "        return 0\n"
	        "    fi\n\n"
	        "    cmd=\"${COMP_WORDS[1]}\"\n"
	        "    case \"$cmd\" in\n"
	        "        help)\n"
	        "            if [[ $COMP_CWORD -eq 2 ]]; then\n"
	        "                COMPREPLY=($(compgen -W \"$all_cmds -h --help\" -- \"$cur\"))\n"
	        "            fi\n"
	        "            return 0\n"
	        "            ;;\n"
	        "        bin)\n"
	        "            if [[ \"$prev\" == \"--tag\" || \"$prev\" == \"--name\" ]]; then\n"
	        "                return 0\n"
	        "            fi\n"
	        "            if [[ $COMP_CWORD -eq 2 ]]; then\n"
	        "                COMPREPLY=($(compgen -W \"list remove --tag --name -h --help\" -- \"$cur\"))\n"
	        "                [[ \"$cur\" != -* ]] && COMPREPLY+=($(compgen -f -- \"$cur\"))\n"
	        "                return 0\n"
	        "            fi\n"
	        "            if [[ \"${COMP_WORDS[2]}\" == \"remove\" && $COMP_CWORD -eq 3 && \"$cur\" != -* ]]; then\n"
	        "                local mdir=\"${XDG_DATA_HOME:-$HOME/.local/share}/rice/bins\"\n"
	        "                if [[ -d \"$mdir\" ]]; then\n"
	        "                    local names=()\n"
	        "                    for m in \"$mdir\"/*.manifest; do\n"
	        "                        [[ -e \"$m\" ]] && names+=(\"$(basename \"$m\" .manifest)\")\n"
	        "                    done\n"
	        "                    COMPREPLY=($(compgen -W \"${names[*]}\" -- \"$cur\"))\n"
	        "                fi\n"
	        "                return 0\n"
	        "            fi\n"
	        "            if [[ \"${COMP_WORDS[2]}\" == \"list\" || \"${COMP_WORDS[2]}\" == \"remove\" ]]; then\n"
	        "                COMPREPLY=($(compgen -W \"-h --help\" -- \"$cur\"))\n"
	        "            elif [[ \"$cur\" == -* ]]; then\n"
	        "                COMPREPLY=($(compgen -W \"--tag --name -h --help\" -- \"$cur\"))\n"
	        "            else\n"
	        "                COMPREPLY=($(compgen -f -- \"$cur\"))\n"
	        "            fi\n"
	        "            return 0\n"
	        "            ;;\n");

	for (size_t i = 0; i < N_COMMANDS; i++) {
		const struct rice_command_help *c = &COMMANDS[i];
		if (strcmp(c->name, "help") == 0 || strcmp(c->name, "bin") == 0)
			continue;
		fprintf(f, "        %s", c->name);
		if (c->alias)
			fprintf(f, "|%s", c->alias);
		fprintf(f, ")\n");
		if (c->n_args > 0 && strcmp(c->name, "init") != 0 && strcmp(c->name, "switch") != 0) {
			fprintf(f,
			        "            if [[ \"$cur\" == -* ]]; then\n"
			        "                COMPREPLY=($(compgen -W \"");
			print_cmd_opts_space(f, c);
			fprintf(f,
			        "\" -- \"$cur\"))\n"
			        "            else\n"
			        "                COMPREPLY=($(compgen -f -- \"$cur\"))\n"
			        "            fi\n");
		} else {
			fprintf(f, "            COMPREPLY=($(compgen -W \"");
			print_cmd_opts_space(f, c);
			fprintf(f, "\" -- \"$cur\"))\n");
		}
		fprintf(f, "            return 0\n            ;;\n");
	}

	fprintf(f,
	        "    esac\n"
	        "}\n"
	        "complete -F _rice rice\n");

	fclose(f);
	return 0;
}

static void fputs_sq(FILE *f, const char *s)
{
	for (; *s; s++) {
		if (*s == '\'')
			fputs("'\\''", f);
		else
			fputc(*s, f);
	}
}

static int gen_zsh(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f) {
		perror(path);
		return 1;
	}

	fprintf(f,
	        "#compdef rice\n\n"
	        "_rice_commands() {\n"
	        "    local -a commands\n"
	        "    commands=(\n");
	for (size_t i = 0; i < N_COMMANDS; i++) {
		fprintf(f, "        '%s:", COMMANDS[i].name);
		fputs_sq(f, COMMANDS[i].summary);
		fprintf(f, "'\n");
		if (COMMANDS[i].alias) {
			fprintf(f, "        '%s:Alias for %s'\n",
			        COMMANDS[i].alias, COMMANDS[i].name);
		}
	}
	fprintf(f,
	        "    )\n"
	        "    _describe -t commands 'rice command' commands\n"
	        "}\n\n"
	        "_rice() {\n"
	        "    if (( CURRENT == 2 )); then\n"
	        "        local -a gopts\n"
	        "        gopts=(\n"
	        "            '-h:Show compact help'\n"
	        "            '--help:Show full help'\n"
	        "            '-V:Show version'\n"
	        "            '--version:Show version'\n"
	        "        )\n"
	        "        _describe -t options 'global option' gopts\n"
	        "        _rice_commands\n"
	        "        return\n"
	        "    fi\n\n"
	        "    case \"$words[2]\" in\n"
	        "        help)\n"
	        "            if (( CURRENT == 3 )); then\n"
	        "                _rice_commands\n"
	        "            fi\n"
	        "            ;;\n"
	        "        bin)\n"
	        "            if (( CURRENT == 3 )); then\n"
	        "                local -a bsub\n"
	        "                bsub=('list:List installed binaries' 'remove:Remove an installed binary')\n"
	        "                _describe -t subcommands 'bin subcommand' bsub\n"
	        "            fi\n"
	        "            _arguments \\\n"
	        "                '--tag[Release tag]:version:' \\\n"
	        "                '--name[Installed command name]:name:' \\\n"
	        "                '(-h --help)'{-h,--help}'[Show help]' \\\n"
	        "                '*:file:_files'\n"
	        "            ;;\n");

	for (size_t i = 0; i < N_COMMANDS; i++) {
		const struct rice_command_help *c = &COMMANDS[i];
		if (strcmp(c->name, "help") == 0 || strcmp(c->name, "bin") == 0)
			continue;
		fprintf(f, "        %s", c->name);
		if (c->alias)
			fprintf(f, "|%s", c->alias);
		fprintf(f, ")\n            _arguments \\\n");
		if (strcmp(c->name, "init") == 0)
			fprintf(f, "                '(-f --force)'{-f,--force}'[Reinitialize existing repository]' \\\n");
		else if (strcmp(c->name, "pull") == 0)
			fprintf(f, "                '-f[Allow pulling with local changes]' \\\n");
		else if (strcmp(c->name, "switch") == 0)
			fprintf(f, "                '-c[Create branch if missing]' \\\n");
		else if (strcmp(c->name, "branches") == 0)
			fprintf(f, "                '(-a --all)'{-a,--all}'[List remote branches too]' \\\n");
		else if (strcmp(c->name, "install") == 0)
			fprintf(f, "                '(-e --edit)'{-e,--edit}'[Edit manifest before installing]' \\\n");
		fprintf(f, "                '(-h --help)'{-h,--help}'[Show help]'");
		if (c->n_args > 0 && strcmp(c->name, "init") != 0 && strcmp(c->name, "switch") != 0)
			fprintf(f, " \\\n                '*:file:_files'");
		fprintf(f, "\n            ;;\n");
	}

	fprintf(f,
	        "    esac\n"
	        "}\n\n"
	        "_rice \"$@\"\n");

	fclose(f);
	return 0;
}

static int gen_fish(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f) {
		perror(path);
		return 1;
	}

	fprintf(f, "# Fish completion for rice\n");
	fprintf(f, "complete -c rice -n '__fish_use_subcommand' -s h -l help -d 'Show help'\n");
	fprintf(f, "complete -c rice -n '__fish_use_subcommand' -s V -l version -d 'Show version'\n\n");

	for (size_t i = 0; i < N_COMMANDS; i++) {
		const struct rice_command_help *c = &COMMANDS[i];
		fprintf(f, "complete -c rice -f -n '__fish_use_subcommand' -a '%s' -d '", c->name);
		fputs_sq(f, c->summary);
		fprintf(f, "'\n");
		if (c->alias) {
			fprintf(f, "complete -c rice -f -n '__fish_use_subcommand' -a '%s' -d 'Alias for %s'\n",
			        c->alias, c->name);
		}
	}

	fprintf(f, "\n# help subcommand\n");
	for (size_t i = 0; i < N_COMMANDS; i++) {
		fprintf(f, "complete -c rice -f -n '__fish_seen_subcommand_from help' -a '%s' -d '",
		        COMMANDS[i].name);
		fputs_sq(f, COMMANDS[i].summary);
		fprintf(f, "'\n");
		if (COMMANDS[i].alias) {
			fprintf(f, "complete -c rice -f -n '__fish_seen_subcommand_from help' -a '%s' -d 'Alias for %s'\n",
			        COMMANDS[i].alias, COMMANDS[i].name);
		}
	}

	fprintf(f, "\n# bin subcommands and options\n");
	fprintf(f, "complete -c rice -f -n '__fish_seen_subcommand_from bin; and not __fish_seen_subcommand_from list remove' -a 'list' -d 'List installed binaries'\n");
	fprintf(f, "complete -c rice -f -n '__fish_seen_subcommand_from bin; and not __fish_seen_subcommand_from list remove' -a 'remove' -d 'Remove an installed binary'\n");
	fprintf(f, "complete -c rice -n '__fish_seen_subcommand_from bin; and not __fish_seen_subcommand_from list remove' -l tag -r -d 'Release tag'\n");
	fprintf(f, "complete -c rice -n '__fish_seen_subcommand_from bin; and not __fish_seen_subcommand_from list remove' -l name -r -d 'Installed command name'\n");

	fprintf(f, "\n# Per-command options\n");
	for (size_t i = 0; i < N_COMMANDS; i++) {
		const struct rice_command_help *c = &COMMANDS[i];
		char cond[128];
		if (c->alias)
			snprintf(cond, sizeof(cond), "__fish_seen_subcommand_from %s %s", c->name, c->alias);
		else
			snprintf(cond, sizeof(cond), "__fish_seen_subcommand_from %s", c->name);

		int no_files = (c->n_args == 0 || strcmp(c->name, "init") == 0 ||
		                strcmp(c->name, "switch") == 0 || strcmp(c->name, "help") == 0);
		fprintf(f, "complete -c rice %s-n '%s' -s h -l help -d 'Show help'\n",
		        no_files ? "-f " : "", cond);

		if (strcmp(c->name, "init") == 0)
			fprintf(f, "complete -c rice -f -n '%s' -s f -l force -d 'Reinitialize existing repository'\n", cond);
		else if (strcmp(c->name, "pull") == 0)
			fprintf(f, "complete -c rice -f -n '%s' -s f -d 'Allow pulling with local changes'\n", cond);
		else if (strcmp(c->name, "switch") == 0)
			fprintf(f, "complete -c rice -f -n '%s' -s c -d 'Create branch if missing'\n", cond);
		else if (strcmp(c->name, "branches") == 0)
			fprintf(f, "complete -c rice -f -n '%s' -s a -l all -d 'List remote branches too'\n", cond);
		else if (strcmp(c->name, "install") == 0)
			fprintf(f, "complete -c rice -n '%s' -s e -l edit -d 'Edit manifest before installing'\n", cond);
	}

	fclose(f);
	return 0;
}

int main(void)
{
	if (ensure_dir("man") != 0 || ensure_dir("completions") != 0)
		return 1;
	if (gen_man_page("man/rice.1") != 0)
		return 1;
	if (gen_bash("completions/rice.bash") != 0)
		return 1;
	if (gen_zsh("completions/_rice") != 0)
		return 1;
	if (gen_fish("completions/rice.fish") != 0)
		return 1;
	return 0;
}
