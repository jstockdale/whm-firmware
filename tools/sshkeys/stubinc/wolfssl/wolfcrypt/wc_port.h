#pragma once
/* (0.76.0-rc10) wolfCrypt_Init: its first call installs wolfSSL's memory
   tracker as the allocators, as WOLFSSL_TRACK_MEMORY's does (sshkeys_test.c) */
int wolfCrypt_Init(void);
