#ifndef BOT_SEGNALI_H
#define BOT_SEGNALI_H

#include "proc.h"

// Invia il segnale solo se il PID appartiene ancora al processo avviato in 'avvio'
// (il kernel ricicla i PID). Restituisce NULL se inviato, altrimenti il motivo.
const char *segnale_invia(int pid, ull avvio, int segnale);

#endif
