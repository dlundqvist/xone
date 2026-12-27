#! /usr/bin/env bash

OPERATION="insmod"
SUFFIX=".ko"
MESSAGE="Loading"

mapfile -t MODULES_TMP < modules.order
MODULES=("${MODULES_TMP[@]}")
LOADED_MODULES=$(lsmod | cut -d " " -f 1)

is_loaded() {
    grep -Fqx -- "$1" <<< "$LOADED_MODULES"
}

if [[ $1 == "unload" ]]; then
    OPERATION="rmmod -f"
    SUFFIX=""
    MESSAGE="Unloading"

    # array reversing for rmmod
    len=${#MODULES[@]}
    for ((i = 0 ; i < len ; i++)); do
        MODULES[i]=${MODULES_TMP[len - i - 1]}
    done

    grep -qE '(^|/)xone_wired\.o$' modules.order && is_loaded xpad && rmmod -f xpad
    is_loaded mt76x2u && rmmod -f mt76x2u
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
