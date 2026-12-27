#!/usr/bin/env python3
# Takes the default ACL off a new directory, so that files in it get the modes
# that programs ask for. plain() for other scripts, or directories as arguments.
import errno
import os
import sys


def plain(path):
    for name in 'system.posix_acl_default', 'system.posix_acl_access':
        try:
            os.removexattr(path, name)
        except OSError as error:
            if error.errno not in (errno.ENODATA, errno.EOPNOTSUPP):
                raise
    return path


if __name__ == '__main__':
    for directory in sys.argv[1:]:
        plain(directory)
