#! /usr/bin/env bash

OPERATION="insmod"
SUFFIX=".ko"
MESSAGE="Loading"

LOADED_MODULES=$(lsmod | cut -d " " -f 1)

is_loaded() {
    grep -Fqx -- "$1" <<< "$LOADED_MODULES"
}

if [[ $1 == "unload" ]]; then
    OPERATION="rmmod -f"
    SUFFIX=""
    MESSAGE="Unloading"

    mapfile -t MODULES < <(grep '^xone_' <<< "$LOADED_MODULES")

    grep -qE '(^|/)xone_wired\.o$' modules.order && is_loaded xpad && rmmod -f xpad
    is_loaded mt76x2u && rmmod -f mt76x2u
else
    mapfile -t MODULES < modules.order
fi

# make sure ff-memless is loaded as it exports some needed symbols
if [[ $1 != "unload" ]] && ! is_loaded ff_memless; then
    modprobe ff-memless
fi

for module in "${MODULES[@]}"; do
    module="${module%.o}$SUFFIX"

    # remove path and leave only base name
    [[ $1 == "unload" ]] && module=${module##*/}

    # skip rmmod if module is not loaded
    [[ $1 == "unload" ]] && ! is_loaded "$module" && continue

    echo "$MESSAGE $module"
    $OPERATION "$module"
done
