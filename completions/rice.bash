# Bash completion for rice
_rice() {
    local cur prev cmd
    cur="${COMP_WORDS[COMP_CWORD]}"
    prev="${COMP_WORDS[COMP_CWORD-1]}"
    local all_cmds="init add a remove rm discard dis list ls status st diff d push p pull pl switch sw branches br restore rs install i bin doctor help version"

    if [[ $COMP_CWORD -eq 1 ]]; then
        COMPREPLY=($(compgen -W "$all_cmds -h --help -v --version" -- "$cur"))
        return 0
    fi

    cmd="${COMP_WORDS[1]}"
    case "$cmd" in
        help)
            if [[ $COMP_CWORD -eq 2 ]]; then
                COMPREPLY=($(compgen -W "$all_cmds -h --help" -- "$cur"))
            fi
            return 0
            ;;
        bin)
            if [[ "$prev" == "--tag" || "$prev" == "--name" ]]; then
                return 0
            fi
            if [[ $COMP_CWORD -eq 2 ]]; then
                COMPREPLY=($(compgen -W "list ls remove rm --tag --name -h --help" -- "$cur"))
                [[ "$cur" != -* ]] && COMPREPLY+=($(compgen -f -- "$cur"))
                return 0
            fi
            if [[ ( "${COMP_WORDS[2]}" == "remove" || "${COMP_WORDS[2]}" == "rm" ) && "$cur" != -* ]]; then
                local mdir="${XDG_DATA_HOME:-$HOME/.local/share}/rice/bins"
                if [[ -d "$mdir" ]]; then
                    local names=()
                    for m in "$mdir"/*.manifest; do
                        [[ -e "$m" ]] && names+=("$(basename "$m" .manifest)")
                    done
                    COMPREPLY=($(compgen -W "${names[*]}" -- "$cur"))
                fi
                return 0
            fi
            if [[ "${COMP_WORDS[2]}" == "remove" || "${COMP_WORDS[2]}" == "rm" ]]; then
                COMPREPLY=($(compgen -W "-f --force -h --help" -- "$cur"))
                return 0
            fi
            if [[ "${COMP_WORDS[2]}" == "list" || "${COMP_WORDS[2]}" == "ls" ]]; then
                COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            elif [[ "$cur" == -* ]]; then
                COMPREPLY=($(compgen -W "--tag --name -h --help" -- "$cur"))
            else
                COMPREPLY=($(compgen -f -- "$cur"))
            fi
            return 0
            ;;
        init)
            COMPREPLY=($(compgen -W "-f --force -h --help" -- "$cur"))
            return 0
            ;;
        add|a)
            if [[ "$cur" == -* ]]; then
                COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            else
                COMPREPLY=($(compgen -f -- "$cur"))
            fi
            return 0
            ;;
        remove|rm|discard|dis)
            if [[ "$cur" == -* ]]; then
                COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            else
                COMPREPLY=($(compgen -f -- "$cur"))
            fi
            return 0
            ;;
        list|ls)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
        status|st)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
        diff|d)
            if [[ "$cur" == -* ]]; then
                COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            else
                COMPREPLY=($(compgen -f -- "$cur"))
            fi
            return 0
            ;;
        push|p)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
        pull|pl)
            COMPREPLY=($(compgen -W "-f -h --help" -- "$cur"))
            return 0
            ;;
        switch|sw)
            COMPREPLY=($(compgen -W "-c -h --help" -- "$cur"))
            return 0
            ;;
        branches|br)
            COMPREPLY=($(compgen -W "-a --all -h --help" -- "$cur"))
            return 0
            ;;
        restore|rs)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
        install|i)
            if [[ "$cur" == -* ]]; then
                COMPREPLY=($(compgen -W "-e --edit -h --help" -- "$cur"))
            else
                COMPREPLY=($(compgen -f -- "$cur"))
            fi
            return 0
            ;;
        doctor)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
        version)
            COMPREPLY=($(compgen -W "-h --help" -- "$cur"))
            return 0
            ;;
    esac
}
complete -F _rice rice
