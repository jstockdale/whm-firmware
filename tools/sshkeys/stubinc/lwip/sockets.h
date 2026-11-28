#pragma once
/* the host's own socket headers: run.sh renames the calls wh_ssh.c makes
   (accept, send, close, ...) to the test's fakes with -D */
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
