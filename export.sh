# Source this file, from bash or zsh: . path/to/esp-pet-framework/export.sh
# Puts idf.py (in Docker) and espet on the PATH, and sets up completion for espet.
if [ -n "${ZSH_VERSION:-}" ]; then
  eval '_pet_root=${${(%):-%x}:A:h}'
else
  _pet_root=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
fi
case ":$PATH:" in *":$_pet_root/bin:"*) ;; *) export PATH="$_pet_root/bin:$PATH" ;; esac
if [[ $- == *i* ]]; then
  if [ -z "${ZSH_VERSION:-}" ]; then
    eval "$(_ESPET_COMPLETE=source_bash espet)"
  elif typeset -f compdef >/dev/null; then
    eval "$(_ESPET_COMPLETE=source_zsh espet)"
  fi
fi
unset _pet_root
