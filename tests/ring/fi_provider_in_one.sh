#!/bin/sh
# fi_provider_in_one.sh DIR PROGRAM ARGS...: run by the launcher in every
# process. The process that creates DIR first sets FI_PROVIDER, the others
# unset it. The value excludes a provider that does not exist, so libfabric
# picks the same provider in every process.
d=$1
shift
if mkdir "$d" 2>/dev/null; then
  FI_PROVIDER='^no_such_provider'
  export FI_PROVIDER
else
  unset FI_PROVIDER
fi
exec "$@"
