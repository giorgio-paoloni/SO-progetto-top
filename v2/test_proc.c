#include "proc.h"
#include "segnali.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int falliti;
#define VERIFICA(c) \
  do { if (!(c)) { printf("FALLITO %s:%d  %s\n", __FILE__, __LINE__, #c); falliti++; } } while (0)

static const processo_t *cerca(const sistema_t *s, int pid) {
  for (size_t i = 0; i < s->n_proc; i++)
    if (s->proc[i].pid == pid) return &s->proc[i];
  return NULL;
}

static void pausa_ms(long ms) {
  nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL);
}

static void test_stat(void) {
  processo_t p = {0};
  VERIFICA(stat_interpreta("42 (a b) (c) S 7 1 1 0 -1 4194304 1 2 3 4 150 50 9 9 20 -5 3 0 1234 8192 10 "
                           "18446744073709551615 0\n", &p));
  VERIFICA(p.pid == 42 && p.ppid == 7 && p.stato == 'S');
  VERIFICA(!strcmp(p.nome, "a b) (c"));
  VERIFICA(p.tick == 200 && p.priorita == 20 && p.nice == -5 && p.thread == 3);
  VERIFICA(p.avvio == 1234 && p.virt == 8192);
  VERIFICA(p.res == 10ULL * (ull)sysconf(_SC_PAGESIZE));
  VERIFICA(!p.kernel);
  VERIFICA(!stat_interpreta("", &p));
  VERIFICA(!stat_interpreta("42 (troncato) S 1", &p));
  VERIFICA(!stat_interpreta(")(", &p));
}

static void test_formati(void) {
  char b[32];
  formatta_byte(b, sizeof b, 0); VERIFICA(!strcmp(b, "0B"));
  formatta_byte(b, sizeof b, 1024); VERIFICA(!strcmp(b, "1.0K"));
  formatta_byte(b, sizeof b, 215972ULL * 1024); VERIFICA(!strcmp(b, "211M"));
  formatta_byte(b, sizeof b, 1023ULL << 20); VERIFICA(!strcmp(b, "1.0G"));
  formatta_byte(b, sizeof b, ~0ULL); VERIFICA(!strcmp(b, "16.0E"));
  ull hz = (ull)sysconf(_SC_CLK_TCK);
  formatta_tempo(b, sizeof b, 61 * hz + hz / 2); VERIFICA(!strcmp(b, "1:01.50"));
  formatta_tempo(b, sizeof b, 7265 * hz); VERIFICA(!strcmp(b, "2h01:05"));
}

static void test_ordine_e_filtro(void) {
  processo_t v[3] = {{.pid = 3, .res = 5, .nome = "Beta", .utente = "root"},
                     {.pid = 1, .res = 9, .nome = "alfa", .utente = "gio"},
                     {.pid = 2, .res = 5, .nome = "gamma", .utente = "gio"}};
  processi_ordina(v, 3, ORD_RES, true);
  VERIFICA(v[0].pid == 1 && v[1].pid == 2 && v[2].pid == 3); // parita' risolta col PID
  processi_ordina(v, 3, ORD_COMANDO, false);
  VERIFICA(v[0].pid == 1 && v[1].pid == 3 && v[2].pid == 2);
  VERIFICA(processo_corrisponde(&v[1], "bET") && processo_corrisponde(&v[1], "3"));
  VERIFICA(processo_corrisponde(&v[1], "") && !processo_corrisponde(&v[1], "gio"));
}

static void test_dal_vivo(void) {
  pid_t carico = fork();
  if (!carico) for (;;) ;
  pid_t dorme = fork();
  if (!dorme) for (;;) pause();

  sistema_t s = {0};
  VERIFICA(sistema_aggiorna(&s));
  pausa_ms(1000);
  VERIFICA(sistema_aggiorna(&s));

  const processo_t *p = cerca(&s, carico);
  VERIFICA(p && p->cpu > 50 && p->cpu < 115); // un core pieno
  VERIFICA(p && p->ppid == getpid() && p->res > 0 && p->res < p->virt);
  p = cerca(&s, dorme);
  VERIFICA(p && p->cpu < 5 && p->stato == 'S');
  VERIFICA(s.n_cpu >= 2 && s.cpu[0].id == -1 && s.cpu[0].uso > 0 && s.cpu[0].uso <= 100);
  VERIFICA(s.mem_disp <= s.mem_tot);

  ull avvio = p ? p->avvio : 0;
  VERIFICA(segnale_invia(1, 0, SIGTERM) && segnale_invia(0, 0, SIGTERM) && segnale_invia(-1, 0, SIGTERM));
  VERIFICA(segnale_invia(getpid(), processo_avvio(getpid()), SIGKILL));
  VERIFICA(segnale_invia(dorme, avvio + 1, SIGKILL)); // PID riciclato
  VERIFICA(!segnale_invia(dorme, avvio, SIGSTOP));
  pausa_ms(50);
  sistema_aggiorna(&s);
  p = cerca(&s, dorme);
  VERIFICA(p && p->stato == 'T');
  VERIFICA(!segnale_invia(dorme, avvio, SIGCONT));
  VERIFICA(!segnale_invia(dorme, avvio, SIGTERM));
  int stato = 0;
  waitpid(dorme, &stato, 0);
  VERIFICA(WIFSIGNALED(stato) && WTERMSIG(stato) == SIGTERM);
  VERIFICA(segnale_invia(dorme, avvio, SIGTERM));

  kill(carico, SIGKILL);
  waitpid(carico, NULL, 0);
  sistema_libera(&s);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  test_stat();
  test_formati();
  test_ordine_e_filtro();
  test_dal_vivo();
  puts(falliti ? "test: ERRORI" : "test: tutto ok");
  return falliti != 0;
}
