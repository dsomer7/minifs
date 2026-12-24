#!/usr/bin/env bash
# Permissions between different users, without sudo: inside a user namespace, an
# ordinary user can be root, and become other users.
set -u

if [ "${IN_NAMESPACE:-}" != 1 ]; then
    enter=(unshare --user --map-root-user --map-auto --mount --fork)
    if ! "${enter[@]}" true 2> /dev/null; then
        echo "users.sh skipped: this system doesn't allow user namespaces"
        exit 0
    fi
    IN_NAMESPACE=1 exec "${enter[@]}" "$0"
fi

. tests/lib.sh

# as UID COMMAND...: run COMMAND as another user, with a group of the same number
as() {
    setpriv --reuid="$1" --regid="$1" --clear-groups "${@:2}"
}

mount_fs -o allow_other
chmod 755 "$MNT" # (the root directory of the filesystem)
cd "$MNT"
chmod 1777 . # like /tmp: anyone can create, only the owner can delete

as 1001 bash -c 'umask 022; echo private > s; chmod 600 s; echo public > p; ln -s p l'
expect "files belong to their creator" "$(stat -c '%u %g' s l | tr '\n' ' ')" "1001 1001 1001 1001 "
expect "the owner reads" "$(as 1001 cat s)" "private"
expect_error "another user doesn't" "Permission denied" as 1002 cat s
expect "root does" "$(cat s)" "private"
expect "everyone reads" "$(as 1002 cat p)" "public"
expect_error "but doesn't write" "Permission denied" as 1002 bash -c 'echo x >> p'
expect_error "or change the mode" "Operation not permitted" as 1002 chmod 666 p
expect_error "or delete, with the sticky bit" "Operation not permitted" as 1002 unlink p
expect_error "or give it away" "Operation not permitted" as 1001 chown 1002 p
chown :1002 s
chmod 640 s
expect "a group member reads" "$(as 1002 cat s)" "private"
expect_error "a stranger doesn't" "Permission denied" as 1003 cat s
chown 1002 s
expect "chown leaves the group" "$(stat -c '%u %g' s)" "1002 1002"
mkdir shared
chown :1005 shared
chmod 2777 shared
as 1001 touch shared/f
expect "setgid gives the directory's group" "$(stat -c '%u %g' shared/f)" "1001 1005"

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
