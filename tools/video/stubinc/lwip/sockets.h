/* video harness: the host's BSD socket types; every call the firmware
 * makes (socket, bind, setsockopt, sendto, recvfrom, getpeername) is
 * renamed per panel by run_video_harness.sh onto the simulated network */
#pragma once
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
