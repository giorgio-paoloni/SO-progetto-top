#include "proc.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PF_KTHREAD 0x00200000UL // include/linux/sched.h

static void *cresci(void *v, size_t *cap, size_t elemento) {
  size_t nuova = *cap ? *cap * 2 : 64;
  void *r = realloc(v, nuova * elemento);
  if (!r) {
    perror("realloc");
    exit(EXIT_FAILURE); // ncurses, se attiva, ripristina il terminale con atexit (vedi tui.c)
  }
  *cap = nuova;
  return r;
}

// Legge al massimo dim-1 byte e termina la stringa. -1 in caso di errore.
static ssize_t leggi_file(const char *percorso, char *buf, size_t dim) {
  int fd = open(percorso, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t tot = 0;
  ssize_t n;
  while (tot < dim - 1 && (n = read(fd, buf + tot, dim - 1 - tot)) > 0) tot += (size_t)n;
  close(fd);
  buf[tot] = '\0';
  return (ssize_t)tot;
}

bool stat_interpreta(const char *riga, processo_t *p) {
  // Il nome sta tra parentesi e puo' contenere a sua volta spazi e parentesi:
  // l'unico delimitatore affidabile e' l'ULTIMA ')'.
  const char *apre = strchr(riga, '('), *chiude = strrchr(riga, ')');
  if (!apre || !chiude || chiude < apre) return false;

  p->pid = atoi(riga);
  size_t l = (size_t)(chiude - apre - 1);
  if (l >= sizeof p->nome) l = sizeof p->nome - 1;
  memcpy(p->nome, apre + 1, l);
  p->nome[l] = '\0';

  unsigned long flag;
  ull utime, stime;
  long rss;
  // campi 3-24, man 5 proc_pid_stat
  int letti = sscanf(chiude + 1,
                     " %c %d %*d %*d %*d %*d %lu %*u %*u %*u %*u %llu %llu %*d %*d"
                     " %ld %ld %ld %*d %llu %llu %ld",
                     &p->stato, &p->ppid, &flag, &utime, &stime, &p->priorita, &p->nice,
                     &p->thread, &p->avvio, &p->virt, &rss);
  if (letti != 11) return false;

  p->tick = utime + stime;
  p->res = rss > 0 ? (ull)rss * (ull)sysconf(_SC_PAGESIZE) : 0;
  p->kernel = (flag & PF_KTHREAD) != 0;
  return true;
}

ull processo_avvio(int pid) {
  char percorso[64], buf[1024];
  processo_t p;
  snprintf(percorso, sizeof percorso, "/proc/%d/stat", pid);
  if (leggi_file(percorso, buf, sizeof buf) <= 0 || !stat_interpreta(buf, &p)) return 0;
  return p.avvio;
}

// getpwuid puo' essere lenta (LDAP, ...): ogni uid viene risolto una volta sola.
static const char *nome_utente(uid_t uid) {
  static struct { uid_t uid; char nome[24]; } *cache;
  static size_t n, cap;
  for (size_t i = 0; i < n; i++)
    if (cache[i].uid == uid) return cache[i].nome;

  if (n == cap) cache = cresci(cache, &cap, sizeof *cache);
  struct passwd *pw = getpwuid(uid);
  cache[n].uid = uid;
  if (pw) snprintf(cache[n].nome, sizeof cache[n].nome, "%s", pw->pw_name);
  else snprintf(cache[n].nome, sizeof cache[n].nome, "%u", (unsigned)uid);
  return cache[n++].nome;
}

static bool processo_leggi(const char *pid, processo_t *p) {
  char percorso[64], buf[1024];
  struct stat st;
  memset(p, 0, sizeof *p);

  // Il processo puo' terminare tra una lettura e l'altra: in tal caso si salta.
  snprintf(percorso, sizeof percorso, "/proc/%.20s", pid);
  if (stat(percorso, &st) != 0) return false;
  snprintf(percorso, sizeof percorso, "/proc/%.20s/stat", pid);
  if (leggi_file(percorso, buf, sizeof buf) <= 0 || !stat_interpreta(buf, p)) return false;

  p->uid = st.st_uid;
  snprintf(p->utente, sizeof p->utente, "%s", nome_utente(st.st_uid));

  snprintf(percorso, sizeof percorso, "/proc/%.20s/cmdline", pid);
  ssize_t n = leggi_file(percorso, p->cmdline, sizeof p->cmdline);
  while (n > 0 && p->cmdline[n - 1] == '\0') n--;
  for (ssize_t i = 0; i < n; i++)
    if (p->cmdline[i] == '\0') p->cmdline[i] = ' ';
  return true;
}

static int cmp_pid(const void *a, const void *b) {
  const processo_t *x = a, *y = b;
  return (x->pid > y->pid) - (x->pid < y->pid);
}

static bool aggiorna_processi(sistema_t *s, double trascorso) {
  DIR *dir = opendir("/proc");
  if (!dir) return false;

  // Copia ridotta del campione precedente, per calcolare la differenza di tick.
  typedef struct { int pid; ull avvio, tick; } vecchio_t;
  size_t n_vecchi = s->n_proc, k = 0;
  vecchio_t *vecchi = n_vecchi ? malloc(n_vecchi * sizeof *vecchi) : NULL;
  if (!vecchi) n_vecchi = 0;
  if (s->n_proc) qsort(s->proc, s->n_proc, sizeof *s->proc, cmp_pid);
  for (size_t i = 0; i < n_vecchi; i++)
    vecchi[i] = (vecchio_t){s->proc[i].pid, s->proc[i].avvio, s->proc[i].tick};

  s->n_proc = 0;
  struct dirent *voce;
  while ((voce = readdir(dir))) {
    if (!isdigit((unsigned char)voce->d_name[0])) continue;
    if (s->n_proc == s->cap_proc) s->proc = cresci(s->proc, &s->cap_proc, sizeof *s->proc);
    if (processo_leggi(voce->d_name, &s->proc[s->n_proc])) s->n_proc++;
  }
  closedir(dir);
  qsort(s->proc, s->n_proc, sizeof *s->proc, cmp_pid);

  double hz = (double)sysconf(_SC_CLK_TCK);
  for (size_t i = 0; i < s->n_proc; i++) {
    processo_t *p = &s->proc[i];
    while (k < n_vecchi && vecchi[k].pid < p->pid) k++; // entrambi ordinati per PID
    if (k < n_vecchi && vecchi[k].pid == p->pid && vecchi[k].avvio == p->avvio) {
      if (trascorso > 0 && p->tick > vecchi[k].tick)
        p->cpu = (double)(p->tick - vecchi[k].tick) / hz / trascorso * 100;
    } else {
      // Appena comparso (o primo campione): media dalla sua nascita.
      double eta = s->uptime - (double)p->avvio / hz;
      if (eta > 1) p->cpu = (double)p->tick / hz / eta * 100;
    }
    p->mem = s->mem_tot ? (double)p->res * 100 / (double)s->mem_tot : 0;
  }
  free(vecchi);
  return true;
}

static bool aggiorna_cpu(sistema_t *s) {
  FILE *f = fopen("/proc/stat", "re");
  if (!f) return false;

  char *riga = NULL;
  size_t dim = 0, n = 0;
  while (getline(&riga, &dim, f) != -1 && strncmp(riga, "cpu", 3) == 0) {
    int id = isdigit((unsigned char)riga[3]) ? atoi(riga + 3) : -1;
    const char *valori = strchr(riga, ' ');
    ull v[8] = {0}; // user nice system idle iowait irq softirq steal (guest e' gia' in user)
    if (!valori || sscanf(valori, "%llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2],
                          &v[3], &v[4], &v[5], &v[6], &v[7]) < 4)
      continue;
    ull totale = 0;
    for (int i = 0; i < 8; i++) totale += v[i];
    ull attivo = totale - v[3] - v[4];

    if (n == s->cap_cpu) s->cpu = cresci(s->cpu, &s->cap_cpu, sizeof *s->cpu);
    cpu_t *c = &s->cpu[n];
    double uso = 0;
    // Se un core e' stato spento o acceso la posizione cambia: si riparte da zero.
    if (n < s->n_cpu && c->id == id && totale > c->totale && attivo > c->attivo)
      uso = (double)(attivo - c->attivo) * 100 / (double)(totale - c->totale);
    *c = (cpu_t){id, attivo, totale, uso > 100 ? 100 : uso};
    n++;
  }
  s->n_cpu = n;
  free(riga);
  fclose(f);
  return n > 0;
}

static bool aggiorna_memoria(sistema_t *s) {
  FILE *f = fopen("/proc/meminfo", "re");
  if (!f) return false;
  char riga[256], chiave[64];
  ull kb;
  s->mem_cache = 0;
  while (fgets(riga, sizeof riga, f)) {
    if (sscanf(riga, "%63[^:]: %llu", chiave, &kb) != 2) continue;
    ull b = kb * 1024;
    if (!strcmp(chiave, "MemTotal")) s->mem_tot = b;
    else if (!strcmp(chiave, "MemAvailable")) s->mem_disp = b;
    else if (!strcmp(chiave, "Buffers") || !strcmp(chiave, "Cached")) s->mem_cache += b;
    else if (!strcmp(chiave, "SwapTotal")) s->swap_tot = b;
    else if (!strcmp(chiave, "SwapFree")) s->swap_libera = b;
  }
  fclose(f);
  return s->mem_tot > 0;
}

bool sistema_aggiorna(sistema_t *s) {
  char buf[128];
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  double ora = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
  double trascorso = s->istante > 0 ? ora - s->istante : 0;
  s->istante = ora;

  if (leggi_file("/proc/uptime", buf, sizeof buf) <= 0) return false;
  s->uptime = strtod(buf, NULL);
  if (getloadavg(s->carico, 3) != 3) memset(s->carico, 0, sizeof s->carico);

  return aggiorna_cpu(s) && aggiorna_memoria(s) && aggiorna_processi(s, trascorso);
}

void sistema_libera(sistema_t *s) {
  free(s->proc);
  free(s->cpu);
  memset(s, 0, sizeof *s);
}

static ordine_t ord_campo;
static bool ord_decrescente;

static int cmp_processi(const void *a, const void *b) {
  const processo_t *x = a, *y = b;
  int r = 0;
#define CONFRONTA(c) r = (x->c > y->c) - (x->c < y->c)
  switch (ord_campo) {
    case ORD_UTENTE: r = strcasecmp(x->utente, y->utente); break;
    case ORD_VIRT: CONFRONTA(virt); break;
    case ORD_RES: CONFRONTA(res); break;
    case ORD_CPU: CONFRONTA(cpu); break;
    case ORD_MEM: CONFRONTA(mem); break;
    case ORD_TEMPO: CONFRONTA(tick); break;
    case ORD_COMANDO: r = strcasecmp(x->nome, y->nome); break;
    default: CONFRONTA(pid); break;
  }
#undef CONFRONTA
  if (r) return ord_decrescente ? -r : r;
  return cmp_pid(a, b); // a parita' di metrica l'ordine resta stabile tra un refresh e l'altro
}

void processi_ordina(processo_t *v, size_t n, ordine_t campo, bool decrescente) {
  ord_campo = campo;
  ord_decrescente = decrescente;
  if (n) qsort(v, n, sizeof *v, cmp_processi);
}

bool processo_corrisponde(const processo_t *p, const char *testo) {
  char pid[16];
  if (!*testo) return true;
  snprintf(pid, sizeof pid, "%d", p->pid);
  return strcasestr(p->nome, testo) || strcasestr(p->cmdline, testo) ||
         strcasestr(p->utente, testo) || strstr(pid, testo);
}

void formatta_byte(char *dest, size_t dim, ull byte) {
  static const char unita[] = "BKMGTPE";
  double v = (double)byte;
  int u = 0;
  while (v >= 999.5 && u < 6) { // mai piu' di 3 cifre intere
    v /= 1024;
    u++;
  }
  snprintf(dest, dim, u && v < 99.95 ? "%.1f%c" : "%.0f%c", v, unita[u]);
}

void formatta_tempo(char *dest, size_t dim, ull tick) {
  ull hz = (ull)sysconf(_SC_CLK_TCK), sec = tick / hz;
  if (sec < 6000) snprintf(dest, dim, "%llu:%02llu.%02llu", sec / 60, sec % 60, tick % hz * 100 / hz);
  else snprintf(dest, dim, "%lluh%02llu:%02llu", sec / 3600, sec / 60 % 60, sec % 60);
}
