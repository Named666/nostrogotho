#ifndef CONNECTION_ID_H_
#define CONNECTION_ID_H_

#include <stdint.h>

/* Opaque connection ID type (single definition; included by
 * connection_session.h, validation_pool.h and users). Numeric only so
 * worker threads can name a connection without touching session state. */
typedef uintptr_t connection_id_t;

#endif /* CONNECTION_ID_H_ */
