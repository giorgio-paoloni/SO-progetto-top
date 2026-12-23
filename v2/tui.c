#include "tui.h"
#include "proc.h"
#include "segnali.h"

#include <ncurses.h>
#include <langinfo.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

// Tutto gira in un solo thread: il ciclo in tui_avvia aspetta un tasto con timeout,
// aggiorna i dati quando e' ora e ridisegna. Nei signal handler non si chiama MAI
// ncurses (non e' async-signal-safe): si alza solo un flag. Il ridimensionamento
// arriva come tasto KEY_RESIZE.

#define INTERVALO_MS 1000
#define DURATA_MSG_MS 4000
#define DURATA_CIFRE_MS 1500
#define STORIA_MAX 512
#define MIN_RIGHE 14
#define MIN_COL 44
#define RIGA_TABELLA 6 // prima riga di dati (e del corpo delle statistiche: RIGA_TABELLA - 1)
#define N_EASTEREGG 13

// I tasti funzione di ncurses diventano negativi, cosi' non si confondono coi caratteri.
#define FN(k) (-(k))
#define ESC 27

enum { C_ACCENTO = 1, C_OK, C_MEDIO, C_ALTO, C_BARRA, C_SELEZ, C_EGG };

typedef enum { V_LISTA, V_STATISTICHE, V_EASTEREGG } vista_t;
typedef enum { F_NESSUNA, F_AIUTO, F_ORDINA, F_CONFERMA, F_DETTAGLI, F_CERCA } finestra_t;

typedef struct {
  const char *titolo;
  int larghezza;    // 0 = tutto lo spazio rimasto
  bool destra;
  int min_col;      // larghezza minima del terminale per mostrarla
  int ordine;       // ordine_t corrispondente, -1 = non ordinabile
} colonna_t;

enum { K_PID, K_UTENTE, K_STATO, K_PRI, K_NI, K_VIRT, K_RES, K_CPU, K_MEM, K_TEMPO, K_COMANDO, K_TOT };

static const colonna_t colonne[K_TOT] = {
  [K_PID]     = {"PID", 7, true, 0, ORD_PID},
  [K_UTENTE]  = {"UTENTE", 10, false, 72, ORD_UTENTE},
  [K_STATO]   = {"S", 1, false, 0, -1},
  [K_PRI]     = {"PRI", 4, true, 100, -1},
  [K_NI]      = {"NI", 3, true, 100, -1},
  [K_VIRT]    = {"VIRT", 6, true, 84, ORD_VIRT},
  [K_RES]     = {"RES", 6, true, 0, ORD_RES},
  [K_CPU]     = {"CPU%", 6, true, 0, ORD_CPU},
  [K_MEM]     = {"MEM%", 6, true, 56, ORD_MEM},
  [K_TEMPO]   = {"TEMPO", 10, true, 92, ORD_TEMPO},
  [K_COMANDO] = {"COMANDO", 0, false, 0, ORD_COMANDO},
};

static const char *nomi_ordine[ORD_TOT] = {
  "PID", "Utente", "VIRT (memoria virtuale)", "RES (memoria residente)",
  "CPU%", "MEM%", "Tempo di CPU", "Comando",
};

static struct {
  sistema_t sis;
  bool dati_ok;

  vista_t vista;
  finestra_t finestra;

  // lista
  size_t *visibili;     // indici in sis.proc dopo il filtro
  size_t n_visibili, cap_visibili;
  size_t sel, cima;     // posizioni in visibili
  int sel_pid;          // la selezione segue il processo, non la riga
  ordine_t ordine;
  bool decrescente, cmd_completo, mostra_kernel, pausa;
  char filtro[64], filtro_prec[64];
  char cifre[12];       // PID digitato dall'utente
  double cifre_scade;

  int menu_ordine;

  // processo a cui si riferiscono conferma e dettagli, fissato all'apertura
  processo_t bersaglio;
  bool bersaglio_vivo;
  int segnale;

  int stat_scorri;
  double storia_cpu[STORIA_MAX], storia_mem[STORIA_MAX];
  size_t n_storia;      // campioni totali raccolti

  int egg;
  short egg_colore;

  char msg[160];
  bool msg_errore;
  double msg_scade;
} ui;

static bool colori, utf8;
static struct utsname macchina;
static volatile sig_atomic_t esci;

static void su_segnale(int sig) { (void)sig; esci = 1; }

static double adesso_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void messaggio(bool errore, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(ui.msg, sizeof ui.msg, fmt, ap);
  va_end(ap);
  ui.msg_errore = errore;
  ui.msg_scade = adesso_ms() + DURATA_MSG_MS;
}

// ---------------------------------------------------------------- disegno

static attr_t colore(int coppia) { return colori ? COLOR_PAIR(coppia) : A_NORMAL; }
static attr_t attr_barra(void) { return colori ? COLOR_PAIR(C_BARRA) : A_REVERSE; }
static attr_t attr_selez(void) { return colori ? COLOR_PAIR(C_SELEZ) | A_BOLD : A_REVERSE | A_BOLD; }

static attr_t colore_uso(double perc) {
  return colore(perc >= 80 ? C_ALTO : perc >= 50 ? C_MEDIO : C_OK);
}

// Stampa al massimo 'largh' colonne; ritorna quante ne ha usate. I nomi dei processi
// possono contenere qualsiasi byte: quelli non stampabili diventano '?'.
static int testo(int y, int x, int largh, attr_t attr, const char *s) {
  if (y < 0 || y >= LINES || x < 0 || x >= COLS) return 0;
  if (largh > COLS - x) largh = COLS - x;
  wchar_t buf[1024];
  size_t n = 0;
  int usate = 0;
  mbstate_t st;
  memset(&st, 0, sizeof st);
  while (*s && n < sizeof buf / sizeof *buf - 1) {
    wchar_t c;
    size_t l = mbrtowc(&c, s, MB_LEN_MAX, &st);
    if (l == (size_t)-1 || l == (size_t)-2 || l == 0) {
      c = L'?';
      l = 1;
      memset(&st, 0, sizeof st);
    }
    int w = wcwidth(c);
    if (w < 0) {
      c = L'?';
      w = 1;
    }
    if (usate + w > largh) break;
    buf[n++] = c;
    usate += w;
    s += l;
  }
  buf[n] = L'\0';
  attrset(attr);
  mvaddwstr(y, x, buf);
  attrset(A_NORMAL);
  return usate;
}

__attribute__((format(printf, 5, 6)))
static int testof(int y, int x, int largh, attr_t attr, const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  return testo(y, x, largh, attr, buf);
}

static int larghezza(const char *s) {
  wchar_t buf[256];
  size_t n = mbstowcs(buf, s, 255);
  if (n == (size_t)-1) return (int)strlen(s);
  buf[n] = L'\0';
  int w = wcswidth(buf, n);
  return w < 0 ? (int)n : w;
}

static void riempi(int y, int x, int largh, attr_t attr) {
  if (largh <= 0) return;
  attrset(attr);
  mvhline(y, x, ' ', largh);
  attrset(A_NORMAL);
}

// "NOME [######......]  42.0%  dettaglio" su 'largh' colonne
static void barra(int y, int x, int largh, const char *nome, double perc, const char *dettaglio) {
  int l_nome = 6, l_det = dettaglio ? 15 : 0;
  int corpo = largh - l_nome - 7 - l_det;
  if (corpo < 4) return;
  if (perc < 0) perc = 0;
  if (perc > 100) perc = 100;
  int pieni = (int)(perc * corpo / 100 + 0.5);
  if (perc > 0 && pieni == 0) pieni = 1;

  testo(y, x, l_nome - 1, colore(C_ACCENTO) | A_BOLD, nome);
  x += l_nome;
  for (int i = 0; i < corpo; i++)
    testo(y, x + i, 1, i < pieni ? colore_uso(perc) : A_DIM,
          i < pieni ? (utf8 ? "█" : "#") : (utf8 ? "░" : "."));
  testof(y, x + corpo, 7, A_BOLD, "%6.1f%%", perc);
  if (dettaglio) testo(y, x + corpo + 9, l_det - 2, A_NORMAL, dettaglio);
}

// Riquadro centrato con titolo. Ritorna false se non entra nel terminale.
static bool riquadro(int h, int w, const char *titolo, int *y0, int *x0) {
  if (h > LINES || w > COLS) return false;
  int y = (LINES - h) / 2, x = (COLS - w) / 2;
  attr_t a = colore(C_ACCENTO);
  for (int i = 0; i < h; i++) riempi(y + i, x, w, A_NORMAL);
  attrset(a);
  mvhline(y, x, ACS_HLINE, w);
  mvhline(y + h - 1, x, ACS_HLINE, w);
  mvvline(y, x, ACS_VLINE, h);
  mvvline(y, x + w - 1, ACS_VLINE, h);
  mvaddch(y, x, ACS_ULCORNER);
  mvaddch(y, x + w - 1, ACS_URCORNER);
  mvaddch(y + h - 1, x, ACS_LLCORNER);
  mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);
  attrset(A_NORMAL);
  testof(y, x + 2, w - 4, a | A_BOLD, " %s ", titolo);
  *y0 = y;
  *x0 = x;
  return true;
}

typedef struct { const char *tasto, *nome; } voce_t;

static void pie_di_pagina(const voce_t *v) {
  int y = LINES - 1, x = 0;
  riempi(y, 0, COLS, attr_barra());
  for (; v->tasto; v++) {
    int w = larghezza(v->tasto) + larghezza(v->nome) + 3;
    if (x + w > COLS) break;
    x += testof(y, x, COLS, attr_barra() | A_BOLD | (colori ? 0 : A_UNDERLINE), " %s", v->tasto);
    x += testof(y, x, COLS, attr_barra(), " %s ", v->nome);
  }
}

static void disegna_testata(void) {
  const sistema_t *s = &ui.sis;
  char ora[16];
  time_t t = time(NULL);
  strftime(ora, sizeof ora, "%H:%M:%S", localtime(&t));

  riempi(0, 0, COLS, attr_barra());
  int x = testo(0, 1, COLS, attr_barra() | A_BOLD, "BOT") + 2;
  testof(0, x, COLS - x - 10, attr_barra(), "%s  %s %s", macchina.nodename, macchina.sysname, macchina.release);
  testo(0, COLS - 9, 8, attr_barra(), ora);

  bool largo = COLS >= 90;
  int l_barre = largo ? COLS - 41 : COLS - 2;
  char a[16], b[16], det[40];
  ull usata = s->mem_tot - s->mem_disp, swap = s->swap_tot - s->swap_libera;

  snprintf(det, sizeof det, "%zu core", s->n_cpu - 1);
  barra(1, 1, l_barre, "CPU", s->cpu[0].uso, det);
  formatta_byte(a, sizeof a, usata);
  formatta_byte(b, sizeof b, s->mem_tot);
  snprintf(det, sizeof det, "%s/%s", a, b);
  barra(2, 1, l_barre, "MEM", (double)usata * 100 / (double)s->mem_tot, det);
  formatta_byte(a, sizeof a, swap);
  formatta_byte(b, sizeof b, s->swap_tot);
  if (s->swap_tot) snprintf(det, sizeof det, "%s/%s", a, b);
  else snprintf(det, sizeof det, "assente");
  barra(3, 1, l_barre, "SWAP", s->swap_tot ? (double)swap * 100 / (double)s->swap_tot : 0, det);

  if (largo) {
    size_t attivi = 0, fermi = 0, zombie = 0;
    for (size_t i = 0; i < s->n_proc; i++) {
      attivi += s->proc[i].stato == 'R';
      fermi += s->proc[i].stato == 'T';
      zombie += s->proc[i].stato == 'Z';
    }
    long up = (long)s->uptime;
    int cx = COLS - 38;
    testo(1, cx, 9, A_DIM, "Carico");
    testof(1, cx + 9, 29, A_BOLD, "%.2f %.2f %.2f", s->carico[0], s->carico[1], s->carico[2]);
    testo(2, cx, 9, A_DIM, "Acceso");
    testof(2, cx + 9, 29, A_BOLD, "%ldg %02ld:%02ld:%02ld", up / 86400, up / 3600 % 24, up / 60 % 60, up % 60);
    testo(3, cx, 9, A_DIM, "Stati");
    testof(3, cx + 9, 29, A_BOLD, "%zu attivi %zu fermi %zu zombie", attivi, fermi, zombie);
  }
}

static int righe_tabella(void) {
  int r = LINES - RIGA_TABELLA - 1;
  return r > 0 ? r : 1;
}

static attr_t colore_stato(char stato) {
  switch (stato) {
    case 'R': return colore(C_OK) | A_BOLD;
    case 'T': case 't': case 'D': return colore(C_MEDIO) | A_BOLD;
    case 'Z': return colore(C_ALTO) | A_BOLD;
    default: return A_DIM;
  }
}

static void disegna_riga(int y, const processo_t *p, bool selezionata) {
  attr_t base = selezionata ? attr_selez() : A_NORMAL;
  if (selezionata) riempi(y, 0, COLS, base);

  int x = 0;
  for (int k = 0; k < K_TOT; k++) {
    const colonna_t *c = &colonne[k];
    if (COLS < c->min_col) continue;
    char b[640];
    attr_t a = A_NORMAL;
    switch (k) {
      case K_PID: snprintf(b, sizeof b, "%d", p->pid); break;
      case K_UTENTE: snprintf(b, sizeof b, "%s", p->utente); a = p->uid == 0 ? A_DIM : A_NORMAL; break;
      case K_STATO: snprintf(b, sizeof b, "%c", p->stato); a = colore_stato(p->stato); break;
      // le priorita' real-time sono negative: -100 e' il massimo
      case K_PRI: snprintf(b, sizeof b, "%ld", p->priorita); break;
      case K_NI: snprintf(b, sizeof b, "%ld", p->nice); break;
      case K_VIRT: formatta_byte(b, sizeof b, p->virt); break;
      case K_RES: formatta_byte(b, sizeof b, p->res); break;
      case K_CPU: snprintf(b, sizeof b, "%.1f", p->cpu); a = p->cpu >= 0.05 ? colore_uso(p->cpu) | A_BOLD : A_DIM; break;
      case K_MEM: snprintf(b, sizeof b, "%.1f", p->mem); a = p->mem >= 0.05 ? colore_uso(p->mem) : A_DIM; break;
      case K_TEMPO: formatta_tempo(b, sizeof b, p->tick); break;
      default:
        if (ui.cmd_completo && *p->cmdline) snprintf(b, sizeof b, "%s", p->cmdline);
        else if (p->kernel) snprintf(b, sizeof b, "[%s]", p->nome);
        else snprintf(b, sizeof b, "%s%s", p->nome, p->stato == 'Z' ? " <zombie>" : "");
        a = p->kernel ? A_DIM : colore(C_ACCENTO);
    }
    int w = c->larghezza ? c->larghezza : COLS - x;
    int l = c->destra ? (int)strlen(b) : 0;
    testo(y, x + (c->destra && l < w ? w - l : 0), w, selezionata ? base : a, b);
    x += w + 1;
  }
}

static void disegna_lista(void) {
  // riga informativa
  int x = 1;
  x += testof(4, x, COLS - x, A_BOLD, "%zu process%s", ui.n_visibili, ui.n_visibili == 1 ? "o" : "i");
  if (*ui.filtro) x += testof(4, x, COLS - x, colore(C_MEDIO) | A_BOLD, "  filtro: %s", ui.filtro);
  if (ui.mostra_kernel) x += testo(4, x, COLS - x, A_DIM, "  +kernel");
  if (*ui.cifre) x += testof(4, x, COLS - x, colore(C_ACCENTO) | A_BOLD, "  vai al PID: %s", ui.cifre);
  if (ui.pausa) testo(4, x, COLS - x, colore(C_ALTO) | A_BOLD, "  IN PAUSA");

  // intestazione
  int y = RIGA_TABELLA - 1;
  x = 0;
  riempi(y, 0, COLS, attr_barra());
  for (int k = 0; k < K_TOT; k++) {
    const colonna_t *c = &colonne[k];
    if (COLS < c->min_col) continue;
    bool attiva = c->ordine == (int)ui.ordine;
    char b[32];
    snprintf(b, sizeof b, "%s%s", c->titolo,
             !attiva ? "" : utf8 ? (ui.decrescente ? "▼" : "▲") : (ui.decrescente ? "-" : "+"));
    int w = c->larghezza ? c->larghezza : COLS - x, l = larghezza(b);
    testo(y, x + (c->destra && l < w ? w - l : 0), w, attr_barra() | (attiva ? A_BOLD : 0), b);
    x += w + 1;
  }

  int righe = righe_tabella();
  for (int i = 0; i < righe && ui.cima + (size_t)i < ui.n_visibili; i++) {
    size_t v = ui.cima + (size_t)i;
    disegna_riga(RIGA_TABELLA + i, &ui.sis.proc[ui.visibili[v]], v == ui.sel);
  }
  if (!ui.n_visibili)
    testo(RIGA_TABELLA + 1, 2, COLS - 2, A_DIM, "Nessun processo trovato. Esc azzera il filtro.");

  static const voce_t voci[] = {
    {"h", "Aiuto"}, {"q", "Esci"}, {"f", "Cerca"}, {"o", "Ordina"}, {"k", "Uccidi"}, {"t", "Termina"},
    {"z", "Sospendi"}, {"r", "Riprendi"}, {"s", "Statistiche"}, {"Invio", "Dettagli"}, {"l", "Comando"},
    {"p", "Pausa"}, {0}};
  pie_di_pagina(voci);
}

// Grafico a colonne degli ultimi campioni, il piu' recente a destra.
static void grafico(int y, int x, int h, int w, const char *nome, const double *storia) {
  static const char *ottavi[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
  testo(y, x, w, colore(C_ACCENTO) | A_BOLD, nome);
  size_t n = ui.n_storia < STORIA_MAX ? ui.n_storia : STORIA_MAX;
  for (int c = 0; c < w; c++) {
    size_t eta = (size_t)(w - 1 - c); // 0 = ultimo campione
    if (eta >= n) {
      testo(y + h, x + c, 1, A_DIM, utf8 ? "·" : ".");
      continue;
    }
    double v = storia[(ui.n_storia - 1 - eta) % STORIA_MAX];
    int livello = (int)(v * h * 8 / 100 + 0.5);
    if (livello < 1) livello = 1;
    for (int r = 0; r < h; r++) {
      int l = livello - r * 8;
      if (l <= 0) break;
      testo(y + h - r, x + c, 1, colore_uso(v), utf8 ? ottavi[l > 8 ? 8 : l] : "#");
    }
  }
}

static void disegna_statistiche(void) {
  const sistema_t *s = &ui.sis;
  int y = RIGA_TABELLA - 1, fine = LINES - 1;
  int h = (fine - y) / 3;
  if (h > 8) h = 8;
  int meta = (COLS - 4) / 2;
  if (h >= 2) {
    grafico(y, 1, h, meta, "CPU nel tempo", ui.storia_cpu);
    grafico(y, meta + 3, h, meta, "Memoria nel tempo", ui.storia_mem);
    y += h + 2;
  }

  char tot[16], usata[16], disp[16], cache[16];
  formatta_byte(tot, sizeof tot, s->mem_tot);
  formatta_byte(usata, sizeof usata, s->mem_tot - s->mem_disp);
  formatta_byte(disp, sizeof disp, s->mem_disp);
  formatta_byte(cache, sizeof cache, s->mem_cache);
  testof(y, 1, COLS - 2, A_NORMAL, "RAM totale %s   usata %s   disponibile %s   cache %s", tot, usata, disp, cache);
  y += 2;

  int core = (int)s->n_cpu - 1;
  int per_riga = COLS / 34 > 0 ? COLS / 34 : 1;
  int w = (COLS - 2) / per_riga;
  int righe = (core + per_riga - 1) / per_riga, spazio = fine - y;
  int max = righe > spazio ? righe - spazio : 0;
  if (ui.stat_scorri > max) ui.stat_scorri = max;
  for (int i = ui.stat_scorri * per_riga; i < core; i++) {
    int r = i / per_riga - ui.stat_scorri;
    if (r >= spazio) break;
    char nome[16];
    snprintf(nome, sizeof nome, "%d", s->cpu[i + 1].id);
    barra(y + r, 1 + i % per_riga * w, w - 2, nome, s->cpu[i + 1].uso, NULL);
  }

  static const voce_t voci[] = {{"b", "Indietro"}, {"↑↓", "Scorri i core"}, {"p", "Pausa"}, {"q", "Esci"}, {0}};
  static const voce_t voci_ascii[] = {{"b", "Indietro"}, {"Su/Giu", "Scorri i core"}, {"p", "Pausa"}, {"q", "Esci"}, {0}};
  pie_di_pagina(utf8 ? voci : voci_ascii);
  if (ui.pausa) testo(4, 1, COLS - 1, colore(C_ALTO) | A_BOLD, "IN PAUSA");
}

static void disegna_easteregg(void) {
  // I disegni sono quelli originali, in ../ee_bot rispetto all'eseguibile.
  static char buf[4096];
  char percorso[PATH_MAX + 32], exe[PATH_MAX];
  buf[0] = '\0';
  ssize_t l = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (l > 0) {
    exe[l] = '\0';
    char *barra_finale = strrchr(exe, '/');
    if (barra_finale) *barra_finale = '\0';
    snprintf(percorso, sizeof percorso, "%s/../ee_bot/bot%d.txt", exe, ui.egg);
    FILE *f = fopen(percorso, "re");
    if (f) {
      buf[fread(buf, 1, sizeof buf - 1, f)] = '\0';
      fclose(f);
    }
  }
  if (!buf[0]) snprintf(buf, sizeof buf, "BOT\n\nUn'idea di Giorgio Paoloni.");

  if (colori) init_pair(C_EGG, ui.egg_colore, -1);
  int y = 2, x = COLS > 64 ? (COLS - 64) / 2 : 1;
  for (char *riga = strtok(buf, "\n"); riga && y < LINES - 1; riga = strtok(NULL, "\n"), y++) {
    char espansa[512];
    size_t n = 0;
    for (char *c = riga; *c && n < sizeof espansa - 9; c++) {
      if (*c == '\t') do espansa[n++] = ' '; while (n % 8);
      else if (*c != '\r') espansa[n++] = *c;
    }
    espansa[n] = '\0';
    testo(y, x, COLS - x, colore(C_EGG) | A_BOLD, espansa);
  }
  static const voce_t voci[] = {{"b", "Indietro"}, {"q", "Esci"}, {0}};
  pie_di_pagina(voci);
}

static void disegna_aiuto(void) {
  static const voce_t voci[] = {
    {"↑ ↓ PagSu PagGiù", "muovi la selezione (anche Inizio e Fine)"},
    {"0-9", "vai al processo con quel PID"},
    {"Invio", "dettagli del processo"},
    {"f  /", "cerca per nome, utente o PID"},
    {"o", "scegli l'ordinamento"},
    {"i", "inverti l'ordinamento"},
    {"l", "comando completo o solo nome"},
    {"x", "mostra i thread del kernel"},
    {"k", "uccidi (SIGKILL)"},
    {"t", "termina con garbo (SIGTERM)"},
    {"z", "sospendi (SIGSTOP)"},
    {"r", "riprendi (SIGCONT)"},
    {"s", "statistiche di CPU e memoria"},
    {"p  Spazio", "metti in pausa l'aggiornamento"},
    {"b  Esc", "torna indietro"},
    {"q", "esci"},
  };
  int n = sizeof voci / sizeof *voci, h = n + 4, w = COLS < 66 ? COLS : 66, y, x;
  if (h > LINES) h = LINES;
  if (!riquadro(h, w, "Aiuto", &y, &x)) return;
  for (int i = 0; i < n && i < h - 2; i++) {
    const char *tasti = voci[i].tasto;
    if (i == 0 && !utf8) tasti = "Frecce, Pag";
    testo(y + 1 + i, x + 2, 17, colore(C_ACCENTO) | A_BOLD, tasti);
    testo(y + 1 + i, x + 20, w - 22, A_NORMAL, voci[i].nome);
  }
  if (h == n + 4) testo(y + h - 2, x + 2, w - 4, A_DIM, "Giorgio Paoloni 1883570 - replica di Top, quindi Bot.");
}

static void disegna_ordina(void) {
  int y, x, w = 40;
  if (!riquadro(ORD_TOT + 4, w, "Ordina per", &y, &x)) return;
  for (int i = 0; i < ORD_TOT; i++) {
    bool sel = i == ui.menu_ordine;
    if (sel) riempi(y + 1 + i, x + 1, w - 2, attr_selez());
    testof(y + 1 + i, x + 2, w - 4, sel ? attr_selez() : A_NORMAL, "%d  %-26s %s", i, nomi_ordine[i],
           i != (int)ui.ordine ? "" : ui.decrescente ? "decr." : "cresc.");
  }
  testo(y + ORD_TOT + 2, x + 2, w - 4, A_DIM, "Invio scegli   i inverti   b annulla");
}

static const char *nome_segnale(int s) {
  return s == SIGKILL ? "Uccidere" : s == SIGTERM ? "Terminare" : "Sospendere";
}

static void disegna_conferma(void) {
  const processo_t *p = &ui.bersaglio;
  int y, x, w = COLS < 60 ? COLS : 60;
  if (!riquadro(7, w, "Conferma", &y, &x)) return;
  int l = testof(y + 2, x + 3, w - 6, A_BOLD, "%s ", nome_segnale(ui.segnale));
  l += testof(y + 2, x + 3 + l, w - 6 - l, colore(C_ALTO) | A_BOLD, "%s", p->nome);
  testof(y + 2, x + 3 + l, w - 6 - l, A_BOLD, " (PID %d)?", p->pid);
  testo(y + 4, x + 3, 12, colore(C_ALTO) | A_BOLD, "[s] Sì");
  testo(y + 4, x + 16, 12, A_BOLD, "[n] No");
}

static const char *descrivi_stato(char s) {
  switch (s) {
    case 'R': return "in esecuzione";
    case 'S': return "in attesa";
    case 'D': return "in attesa di I/O (non interrompibile)";
    case 'T': return "sospeso";
    case 't': return "fermato da un debugger";
    case 'Z': return "zombie";
    case 'I': return "inattivo";
    default: return "sconosciuto";
  }
}

static void disegna_dettagli(void) {
  const processo_t *p = &ui.bersaglio;
  int w = COLS < 76 ? COLS : 76, y, x;
  int l_cmd = w - 4;
  const char *cmd = *p->cmdline ? p->cmdline : "(nessuna riga di comando)";
  int righe_cmd = ((int)strlen(cmd) + l_cmd - 4) / (l_cmd - 3);
  int h = 10 + righe_cmd;
  if (h > LINES) h = LINES;
  if (!riquadro(h, w, p->nome, &y, &x)) return;

  char virt[16], res[16], tempo[32], quando[32] = "?";
  formatta_byte(virt, sizeof virt, p->virt);
  formatta_byte(res, sizeof res, p->res);
  formatta_tempo(tempo, sizeof tempo, p->tick);
  time_t t = time(NULL) - (time_t)(ui.sis.uptime - (double)p->avvio / (double)sysconf(_SC_CLK_TCK));
  strftime(quando, sizeof quando, "%d/%m/%Y %H:%M:%S", localtime(&t));

  y++;
  x += 2;
  int v = x + 10, vw = w - 14;
#define CAMPO(nome, ...) do { testo(y, x, 10, A_DIM, nome); testof(y++, v, vw, A_NORMAL, __VA_ARGS__); } while (0)
  if (ui.bersaglio_vivo) CAMPO("Stato", "%c - %s", p->stato, descrivi_stato(p->stato));
  else {
    testo(y, x, 10, A_DIM, "Stato");
    testo(y++, v, vw, colore(C_ALTO) | A_BOLD, "terminato");
  }
  CAMPO("PID", "%d   (padre %d)", p->pid, p->ppid);
  CAMPO("Utente", "%s   (uid %u)", p->utente, (unsigned)p->uid);
  CAMPO("CPU", "%.1f%%   tempo %s", p->cpu, tempo);
  CAMPO("Memoria", "%.1f%%   RES %s   VIRT %s", p->mem, res, virt);
  CAMPO("Priorità", "%ld   nice %ld   thread %ld", p->priorita, p->nice, p->thread);
  CAMPO("Avviato", "%s", quando);
#undef CAMPO
  y++;
  int fondo = (LINES - h) / 2 + h - 1;
  for (int i = 0; i < righe_cmd && y < fondo; i++, y++) {
    char pezzo[128];
    int n = snprintf(pezzo, sizeof pezzo, "%.*s", l_cmd, cmd);
    if (cmd[n]) { // resta altro testo: non spezzare un carattere UTF-8
      for (int k = 0; k < 3 && ((unsigned char)cmd[n] & 0xC0) == 0x80; k++) n--;
      pezzo[n] = '\0';
    }
    cmd += n;
    testo(y, x, l_cmd, colore(C_ACCENTO), pezzo);
  }
}

static void disegna(void) {
  erase();
  curs_set(0);
  if (LINES < MIN_RIGHE || COLS < MIN_COL) {
    testof(0, 0, COLS, A_BOLD, "Terminale troppo piccolo");
    testof(1, 0, COLS, A_NORMAL, "%dx%d, serve %dx%d", COLS, LINES, MIN_COL, MIN_RIGHE);
    refresh();
    return;
  }
  if (!ui.dati_ok) {
    testo(0, 0, COLS, A_BOLD, "Impossibile leggere /proc (q per uscire)");
    refresh();
    return;
  }

  if (ui.vista == V_EASTEREGG) {
    disegna_easteregg();
  } else {
    disegna_testata();
    if (ui.vista == V_LISTA) disegna_lista();
    else disegna_statistiche();
  }

  if (ui.finestra == F_CERCA) {
    riempi(LINES - 1, 0, COLS, A_NORMAL);
    int x = testo(LINES - 1, 1, COLS, colore(C_ACCENTO) | A_BOLD, "Cerca: ") + 1;
    x += testo(LINES - 1, x, COLS - x - 1, A_BOLD, ui.filtro);
    const char *nota = "Invio conferma   Esc annulla";
    int l = larghezza(nota);
    if (x + l + 3 < COLS) testo(LINES - 1, COLS - l - 1, l, A_DIM, nota);
    curs_set(1);
    move(LINES - 1, x);
  } else if (*ui.msg && adesso_ms() < ui.msg_scade) {
    riempi(LINES - 1, 0, COLS, A_NORMAL);
    testo(LINES - 1, 1, COLS - 1, colore(ui.msg_errore ? C_ALTO : C_OK) | A_BOLD, ui.msg);
  }

  switch (ui.finestra) {
    case F_AIUTO: disegna_aiuto(); break;
    case F_ORDINA: disegna_ordina(); break;
    case F_CONFERMA: disegna_conferma(); break;
    case F_DETTAGLI: disegna_dettagli(); break;
    default: break;
  }
  refresh();
}

// ---------------------------------------------------------------- stato

static void seleziona(size_t pos) {
  if (!ui.n_visibili) {
    ui.sel = ui.cima = 0;
    ui.sel_pid = 0;
    return;
  }
  if (pos >= ui.n_visibili) pos = ui.n_visibili - 1;
  ui.sel = pos;
  ui.sel_pid = ui.sis.proc[ui.visibili[pos]].pid;

  size_t righe = (size_t)righe_tabella();
  if (ui.sel < ui.cima) ui.cima = ui.sel;
  if (ui.sel >= ui.cima + righe) ui.cima = ui.sel - righe + 1;
  if (ui.cima + righe > ui.n_visibili) ui.cima = ui.n_visibili > righe ? ui.n_visibili - righe : 0;
}

// Riapplica ordinamento e filtro mantenendo selezionato lo stesso processo.
static void ricostruisci(void) {
  sistema_t *s = &ui.sis;
  processi_ordina(s->proc, s->n_proc, ui.ordine, ui.decrescente);
  if (s->n_proc > ui.cap_visibili) {
    size_t *v = realloc(ui.visibili, s->cap_proc * sizeof *v);
    if (!v) return;
    ui.visibili = v;
    ui.cap_visibili = s->cap_proc;
  }
  size_t pos = ui.sel;
  ui.n_visibili = 0;
  for (size_t i = 0; i < s->n_proc; i++) {
    const processo_t *p = &s->proc[i];
    if ((p->kernel && !ui.mostra_kernel) || !processo_corrisponde(p, ui.filtro)) continue;
    if (p->pid == ui.sel_pid) pos = ui.n_visibili;
    ui.visibili[ui.n_visibili++] = i;
  }
  seleziona(pos);
}

static void aggiorna(void) {
  ui.dati_ok = sistema_aggiorna(&ui.sis);
  if (!ui.dati_ok) return;
  const sistema_t *s = &ui.sis;

  size_t i = ui.n_storia++ % STORIA_MAX;
  ui.storia_cpu[i] = s->cpu[0].uso;
  ui.storia_mem[i] = (double)(s->mem_tot - s->mem_disp) * 100 / (double)s->mem_tot;

  ui.bersaglio_vivo = false;
  for (size_t k = 0; k < s->n_proc; k++)
    if (s->proc[k].pid == ui.bersaglio.pid && s->proc[k].avvio == ui.bersaglio.avvio) {
      ui.bersaglio = s->proc[k];
      ui.bersaglio_vivo = true;
    }
  ricostruisci();
}

static void nuovo_easteregg(void) {
  ui.egg = rand() % N_EASTEREGG;
  // solo tinte leggibili sia su sfondo chiaro sia su sfondo scuro
  static const short tinte[] = {33, 35, 37, 99, 133, 161, 166, 172, 203};
  ui.egg_colore = COLORS >= 256 ? tinte[rand() % 9] : (short)(1 + rand() % 6);
}

static void cambia_ordine(ordine_t o) {
  if (o == ui.ordine) ui.decrescente = !ui.decrescente;
  // i numeri interessano dal piu' grande, PID e nomi dal primo
  else ui.decrescente = !(o == ORD_PID || o == ORD_UTENTE || o == ORD_COMANDO);
  ui.ordine = o;
  ui.sel_pid = 0;
  ui.sel = ui.cima = 0;
  ricostruisci();
}

static void invia_segnale(int segnale) {
  const processo_t *p = &ui.bersaglio;
  const char *errore = segnale_invia(p->pid, p->avvio, segnale);
  const char *fatto = segnale == SIGKILL ? "ucciso" : segnale == SIGTERM ? "richiesta di terminazione inviata"
                    : segnale == SIGSTOP ? "sospeso" : "ripreso";
  if (errore) messaggio(true, "%s (PID %d): %s", p->nome, p->pid, errore);
  else messaggio(false, "%s (PID %d): %s", p->nome, p->pid, fatto);
}

// Fissa il processo selezionato come bersaglio. false se la lista e' vuota.
static bool scegli_bersaglio(void) {
  if (!ui.n_visibili) return false;
  ui.bersaglio = ui.sis.proc[ui.visibili[ui.sel]];
  ui.bersaglio_vivo = true;
  return true;
}

static void chiedi_segnale(int segnale) {
  if (!scegli_bersaglio()) return;
  ui.segnale = segnale;
  ui.finestra = F_CONFERMA;
}

static void vai_a_pid(int cifra) {
  if (adesso_ms() > ui.cifre_scade) ui.cifre[0] = '\0';
  size_t l = strlen(ui.cifre);
  if (l < sizeof ui.cifre - 1) {
    ui.cifre[l] = (char)cifra;
    ui.cifre[l + 1] = '\0';
  }
  ui.cifre_scade = adesso_ms() + DURATA_CIFRE_MS;
  // prima il PID esatto, altrimenti il primo che inizia con quelle cifre
  size_t trovato = ui.n_visibili;
  l = strlen(ui.cifre);
  for (size_t i = 0; i < ui.n_visibili; i++) {
    char pid[16];
    snprintf(pid, sizeof pid, "%d", ui.sis.proc[ui.visibili[i]].pid);
    if (!strcmp(pid, ui.cifre)) {
      trovato = i;
      break;
    }
    if (trovato == ui.n_visibili && !strncmp(pid, ui.cifre, l)) trovato = i;
  }
  if (trovato < ui.n_visibili) seleziona(trovato);
  else messaggio(true, "Nessun processo in lista con PID %s", ui.cifre);
}

// ---------------------------------------------------------------- tasti

static void tasto_cerca(int k) {
  size_t l = strlen(ui.filtro);
  if (k == '\n' || k == '\r' || k == FN(KEY_ENTER)) {
    ui.finestra = F_NESSUNA;
    return;
  }
  if (k == ESC) {
    strcpy(ui.filtro, ui.filtro_prec);
    ui.finestra = F_NESSUNA;
  } else if (k == FN(KEY_BACKSPACE) || k == 127 || k == 8) {
    while (l && ((unsigned char)ui.filtro[l - 1] & 0xC0) == 0x80) l--; // resto di un carattere UTF-8
    ui.filtro[l ? l - 1 : 0] = '\0';
  } else if (k == FN(KEY_UP) || k == FN(KEY_DOWN)) {
    seleziona(k == FN(KEY_DOWN) ? ui.sel + 1 : ui.sel ? ui.sel - 1 : 0);
    return;
  } else if (k > 0 && iswprint((wint_t)k)) {
    char c[MB_LEN_MAX + 1];
    mbstate_t st;
    memset(&st, 0, sizeof st);
    size_t n = wcrtomb(c, (wchar_t)k, &st);
    if (n == (size_t)-1 || l + n >= sizeof ui.filtro) return;
    memcpy(ui.filtro + l, c, n);
    ui.filtro[l + n] = '\0';
  } else {
    return;
  }
  ui.sel = ui.cima = 0;
  ui.sel_pid = 0;
  ricostruisci();
}

static bool indietro(int k) { return k == ESC || k == 'b' || k == 'B'; }
static bool invio(int k) { return k == '\n' || k == '\r' || k == FN(KEY_ENTER); }

static void tasto_ordina(int k) {
  if (k == FN(KEY_UP)) ui.menu_ordine = (ui.menu_ordine + ORD_TOT - 1) % ORD_TOT;
  else if (k == FN(KEY_DOWN)) ui.menu_ordine = (ui.menu_ordine + 1) % ORD_TOT;
  else if (k == 'i' || k == 'I') cambia_ordine(ui.ordine);
  else if (indietro(k) || k == 'o' || k == 'O') ui.finestra = F_NESSUNA;
  else if (invio(k) || (k >= '0' && k < '0' + ORD_TOT)) {
    ordine_t o = (ordine_t)(invio(k) ? ui.menu_ordine : k - '0');
    if (o != ui.ordine) cambia_ordine(o); // l'inversione e' solo sul tasto i
    ui.finestra = F_NESSUNA;
  }
}

static void tasto_lista(int k) {
  size_t pagina = (size_t)righe_tabella();
  if (k >= '0' && k <= '9') {
    vai_a_pid(k);
    return;
  }
  ui.cifre[0] = '\0';
  switch (k) {
    case FN(KEY_UP): seleziona(ui.sel ? ui.sel - 1 : 0); break;
    case FN(KEY_DOWN): seleziona(ui.sel + 1); break;
    case FN(KEY_PPAGE): seleziona(ui.sel > pagina ? ui.sel - pagina : 0); break;
    case FN(KEY_NPAGE): seleziona(ui.sel + pagina); break;
    case FN(KEY_HOME): seleziona(0); break;
    case FN(KEY_END): seleziona(ui.n_visibili); break;
    case '\n': case '\r': case FN(KEY_ENTER): if (scegli_bersaglio()) ui.finestra = F_DETTAGLI; break;
    case 'f': case 'F': case '/':
      strcpy(ui.filtro_prec, ui.filtro);
      ui.finestra = F_CERCA;
      break;
    case 'o': case 'O': ui.menu_ordine = (int)ui.ordine; ui.finestra = F_ORDINA; break;
    case 'i': case 'I': cambia_ordine(ui.ordine); break;
    case 'l': case 'L': ui.cmd_completo = !ui.cmd_completo; break;
    case 'x': case 'X': ui.mostra_kernel = !ui.mostra_kernel; ricostruisci(); break;
    case 'k': case 'K': chiedi_segnale(SIGKILL); break;
    case 't': case 'T': chiedi_segnale(SIGTERM); break;
    case 'z': case 'Z': chiedi_segnale(SIGSTOP); break;
    case 'r': case 'R': if (scegli_bersaglio()) invia_segnale(SIGCONT); break;
    case 's': case 'S': ui.vista = V_STATISTICHE; ui.stat_scorri = 0; break;
    case 'e': case 'E': ui.vista = V_EASTEREGG; nuovo_easteregg(); break;
    case ESC: ui.filtro[0] = '\0'; ricostruisci(); break;
    default: break;
  }
}

static void gestisci_tasto(int k) {
  if (k == FN(KEY_RESIZE)) {
    seleziona(ui.sel); // la riga selezionata deve restare visibile
    return;
  }
  // Con lo schermo troppo piccolo le finestre non si vedono: nessun comando alla cieca.
  if (LINES < MIN_RIGHE || COLS < MIN_COL || !ui.dati_ok) {
    if (k == 'q' || k == 'Q') esci = 1;
    return;
  }

  switch (ui.finestra) {
    case F_CERCA: tasto_cerca(k); return;
    case F_ORDINA: tasto_ordina(k); return;
    case F_CONFERMA:
      if (k == 's' || k == 'S' || k == 'y' || k == 'Y') {
        ui.finestra = F_NESSUNA;
        invia_segnale(ui.segnale);
      } else if (indietro(k) || k == 'n' || k == 'N') {
        ui.finestra = F_NESSUNA;
      }
      return;
    case F_AIUTO:
    case F_DETTAGLI:
      if (indietro(k) || invio(k) || k == 'q' || k == 'Q' || k == 'h' || k == 'H') ui.finestra = F_NESSUNA;
      return;
    case F_NESSUNA: break;
  }

  if (k == 'q' || k == 'Q') esci = 1;
  else if (k == 'h' || k == 'H' || k == '?') ui.finestra = F_AIUTO;
  else if (k == 'p' || k == 'P' || k == ' ') ui.pausa = !ui.pausa;
  else if (ui.vista == V_LISTA) tasto_lista(k);
  else if (indietro(k)) ui.vista = V_LISTA;
  else if (k == FN(KEY_DOWN)) ui.stat_scorri++;
  else if (k == FN(KEY_UP) && ui.stat_scorri > 0) ui.stat_scorri--;
}

// ---------------------------------------------------------------- avvio

static void ripristina_terminale(void) {
  if (!isendwin()) endwin();
}

int tui_avvia(void) {
  utf8 = !strcmp(nl_langinfo(CODESET), "UTF-8");
  uname(&macchina);
  srand((unsigned)time(NULL));
  ui.ordine = ORD_CPU;
  ui.decrescente = true;

  // Primi due campioni ravvicinati, per mostrare subito percentuali reali.
  if (!sistema_aggiorna(&ui.sis)) {
    fprintf(stderr, "bot: impossibile leggere /proc\n");
    return 1;
  }
  nanosleep(&(struct timespec){0, 200 * 1000000L}, NULL);

  initscr(); // in caso di errore termina il programma da sola
  atexit(ripristina_terminale);
  struct sigaction sa = {.sa_handler = su_segnale};
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);

  cbreak();
  noecho();
  keypad(stdscr, TRUE);
  set_escdelay(25);
  colori = has_colors() && !getenv("NO_COLOR");
  if (colori) {
    start_color();
    use_default_colors();
    init_pair(C_ACCENTO, COLOR_CYAN, -1);
    init_pair(C_OK, COLOR_GREEN, -1);
    init_pair(C_MEDIO, COLOR_YELLOW, -1);
    init_pair(C_ALTO, COLOR_RED, -1);
    init_pair(C_BARRA, COLOR_WHITE, COLOR_BLUE);
    init_pair(C_SELEZ, COLOR_BLACK, COLOR_CYAN);
  }

  double prossimo = 0;
  while (!esci) {
    double ora = adesso_ms();
    if (ora >= prossimo) {
      if (!ui.pausa) aggiorna();
      if (ui.vista == V_EASTEREGG) nuovo_easteregg();
      prossimo = ora + INTERVALO_MS;
    }
    if (*ui.cifre && ora > ui.cifre_scade) ui.cifre[0] = '\0';
    disegna();

    double attesa = prossimo - adesso_ms();
    timeout(attesa > 1 ? (int)attesa : 1);
    wint_t c;
    int r = get_wch(&c);
    if (r == KEY_CODE_YES) gestisci_tasto(FN((int)c));
    else if (r == OK) gestisci_tasto((int)c);
  }

  endwin();
  sistema_libera(&ui.sis);
  free(ui.visibili);
  return 0;
}
