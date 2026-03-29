#ifndef AUTH_H
#define AUTH_H

#include <stddef.h>
#include "protocol.h"

/* users.txt format:  username:sha256hex:permissions
 * permissions: 'rw' = read+write, 'r' = read-only
 *
 * Example:
 *   alice:5e884898da28047151d0e56f8dc6292773603d0d6aabbdd62a11ef721d1542d8:rw
 *   bob:6b86b273ff34fce19d6b804eff5a3f5747ada4eaa22f1d49c01e52ddb7875b4b:r
 */

typedef struct {
    char     username[MAX_USERNAME];
    char     token[MAX_TOKEN];
    uint8_t  can_write;
    int      valid;
} AuthSession;

/* initialise auth from users file */
int  auth_init(const char *users_file);

/* verify username+password, fill session on success */
int  auth_login(const char *username, const char *password, AuthSession *out);

/* validate token (called per request) */
int  auth_check_token(const char *token, AuthSession *out);

/* revoke token on disconnect */
void auth_logout(const char *token);

/* add a new user (write to users file) */
int  auth_add_user(const char *username, const char *password, int can_write);

/* simple SHA-256 hex (included inline – no openssl dep) */
void sha256_hex(const char *input, size_t len, char out[65]);

#endif /* AUTH_H */
