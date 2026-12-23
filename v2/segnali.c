#include "segnali.h"

#include <errno.h>
#include <signal.h>
#include <unistd.h>

const char *segnale_invia(int pid, ull avvio, int segnale) {
  // 0 e i negativi indicano gruppi di processi, 1 e' init (man 2 kill)
  if (pid <= 1) return "PID protetto";
  if (pid == (int)getpid()) return "sono io!";
  if (processo_avvio(pid) != avvio) return "il processo non esiste più";
  if (kill(pid, segnale) == 0) return NULL;
  if (errno == EPERM) return "permesso negato";
  if (errno == ESRCH) return "il processo non esiste più";
  return "errore di sistema";
}
