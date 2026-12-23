#ifndef BOT_PROC_H
#define BOT_PROC_H

// Lettura delle informazioni da /proc. Nessuna dipendenza da ncurses.

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef unsigned long long ull;

typedef struct {
  int pid, ppid;
  uid_t uid;
  char utente[24];
  char nome[64];      // campo comm
  char cmdline[512];  // argomenti separati da spazio; vuota per i thread del kernel e gli zombie
  char stato;         // R S D T Z ...
  long priorita, nice, thread;
  ull tick;           // utime + stime
  ull avvio;          // tick dal boot: insieme al PID identifica il processo
  ull virt, res;      // byte
  double cpu;         // % di un core dall'ultimo campione (puo' superare 100 con piu' thread)
  double mem;         // % della RAM
  bool kernel;
} processo_t;

typedef struct {
  int id;             // -1 = totale
  ull attivo, totale; // tick
  double uso;         // % dall'ultimo campione
} cpu_t;

typedef struct {
  processo_t *proc;
  size_t n_proc, cap_proc;

  cpu_t *cpu;         // cpu[0] = totale, poi i singoli core
  size_t n_cpu, cap_cpu;

  // byte
  ull mem_tot, mem_disp, mem_cache, swap_tot, swap_libera;
  double carico[3];
  double uptime;      // secondi
  double istante;     // CLOCK_MONOTONIC dell'ultimo campione, 0 = mai campionato
} sistema_t;

typedef enum {
  ORD_PID, ORD_UTENTE, ORD_VIRT, ORD_RES, ORD_CPU, ORD_MEM, ORD_TEMPO, ORD_COMANDO, ORD_TOT
} ordine_t;

// Aggiorna tutti i dati. false se /proc non e' leggibile.
bool sistema_aggiorna(sistema_t *s);
void sistema_libera(sistema_t *s);

void processi_ordina(processo_t *v, size_t n, ordine_t campo, bool decrescente);
bool processo_corrisponde(const processo_t *p, const char *testo);

// Interpreta una riga di /proc/[pid]/stat (res e' convertita in byte).
bool stat_interpreta(const char *riga, processo_t *p);
// Tick di avvio del processo, 0 se non esiste (piu').
ull processo_avvio(int pid);

void formatta_byte(char *dest, size_t dim, ull byte);
void formatta_tempo(char *dest, size_t dim, ull tick);

#endif
