/* https_service - the host's outbound HTTPS for plugins (nip_https_service_t),
 * over https_get.c and the shared BearSSL trust store (acquire_tls.h). */
#ifndef HTTPS_SERVICE_H_
#define HTTPS_SERVICE_H_

#include "nips/nip_plugin.h"

extern const nip_https_service_t core_https_service;

#endif
