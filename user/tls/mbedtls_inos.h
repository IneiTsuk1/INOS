/* What of Mbed TLS inos uses: a TLS client, for versions 1.2 and 1.3. This
   replaces the library's own mbedtls_config.h, and crypto_inos.h its
   crypto_config.h. What is not named here is not built (docs/tls.md). */
#pragma once

#define MBEDTLS_CONFIG_VERSION 0x04000000

/* The protocol. Without: DTLS, sessions that go on later, keys shared
   beforehand, renegotiation, and everything of a server's. */
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE       /* some boxes on the way want it */
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE           /* TLS 1.3 needs it */
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET

/* TLS 1.2 only with a new key for each connection (forward secrecy). */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED

/* Certificates. */
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT
#define MBEDTLS_X509_REMOVE_INFO                    /* no texts about certificates */
#define MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK   /* trust.c finds the issuer */
