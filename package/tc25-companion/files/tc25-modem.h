#ifndef TC25_MODEM_H
#define TC25_MODEM_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

struct tc25_modem {
	pthread_t worker;
	atomic_int ready;
	int running;
};

void tc25_modem_start(struct tc25_modem *modem);
void tc25_modem_ready(struct tc25_modem *modem, uint8_t ready);
void tc25_modem_stop(struct tc25_modem *modem);
int tc25_modem_status(void);

#endif
