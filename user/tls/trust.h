/* The authorities this computer trusts: every certificate in the .pem files
   of /etc/certificates. */
#pragma once
#include "mbedtls/x509_crt.h"

#define TRUST_DIR "/etc/certificates"

/* Read them, the first time. Returns how many there are. */
int trust_load(void);

/* For mbedtls_ssl_conf_ca_cb: those that may have signed `child`. */
int trust_find(void *unused, const mbedtls_x509_crt *child, mbedtls_x509_crt **found);
