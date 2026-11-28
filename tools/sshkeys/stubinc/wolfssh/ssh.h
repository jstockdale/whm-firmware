#pragma once
/* the SSH key store's host test: wolfSSH as far as wh_ssh.c needs it. The
   fake handshake (sshkeys_test.c) calls the server's user-auth callback
   with the key the test's client offers */
#include "wolfssl/wolfcrypt/memory.h"
typedef struct t_wolfssh WOLFSSH;
typedef struct t_wolfssh_ctx WOLFSSH_CTX;
enum { WS_SUCCESS = 0, WS_FATAL_ERROR = -1, WS_WANT_READ = -1001, WS_WANT_WRITE = -1002,
       WS_REKEYING = -1090, WS_RESOURCE_E = -1036 };
enum { WOLFSSH_ENDPOINT_SERVER = 0, WOLFSSH_ENDPOINT_CLIENT = 1 };
enum { WOLFSSH_FORMAT_ASN1 = 0, WOLFSSH_FORMAT_PEM = 1, WOLFSSH_FORMAT_RAW = 2 };
enum { WOLFSSH_USERAUTH_PASSWORD = 0, WOLFSSH_USERAUTH_PUBLICKEY = 1 };
enum { WOLFSSH_USERAUTH_SUCCESS = 0, WOLFSSH_USERAUTH_FAILURE = 1,
       WOLFSSH_USERAUTH_INVALID_USER = 2, WOLFSSH_USERAUTH_INVALID_PASSWORD = 3,
       WOLFSSH_USERAUTH_INVALID_PUBLICKEY = 4 };
enum { WOLFSSH_SESSION_UNKNOWN = 0, WOLFSSH_SESSION_SHELL = 1, WOLFSSH_SESSION_EXEC = 2,
       WOLFSSH_SESSION_SUBSYSTEM = 3, WOLFSSH_SESSION_TERMINAL = 4 };
typedef struct {
    const byte *publicKeyType; word32 publicKeyTypeSz;
    const byte *publicKey; word32 publicKeySz;
} WS_UserAuthData_PublicKey;
typedef struct {
    byte type;
    const byte *username; word32 usernameSz;
    union { WS_UserAuthData_PublicKey publicKey; } sf;
} WS_UserAuthData;
typedef int (*WS_CallbackUserAuth)(byte, WS_UserAuthData *, void *);
int wolfSSH_Init(void);
WOLFSSH_CTX *wolfSSH_CTX_new(byte side, void *heap);
void wolfSSH_CTX_free(WOLFSSH_CTX *c);
int wolfSSH_CTX_SetWindowPacketSize(WOLFSSH_CTX *c, word32 w, word32 p);
int wolfSSH_CTX_UsePrivateKey_buffer(WOLFSSH_CTX *c, const byte *k, word32 n, int fmt);
void wolfSSH_SetUserAuth(WOLFSSH_CTX *c, WS_CallbackUserAuth cb);
WOLFSSH *wolfSSH_new(WOLFSSH_CTX *c);
void wolfSSH_free(WOLFSSH *s);
int wolfSSH_set_fd(WOLFSSH *s, int fd);
int wolfSSH_accept(WOLFSSH *s);
int wolfSSH_get_error(const WOLFSSH *s);
int wolfSSH_GetSessionType(const WOLFSSH *s);
const char *wolfSSH_GetSessionCommand(const WOLFSSH *s);
int wolfSSH_stream_send(WOLFSSH *s, byte *b, word32 n);
int wolfSSH_stream_read(WOLFSSH *s, byte *b, word32 n);
int wolfSSH_stream_exit(WOLFSSH *s, int status);
