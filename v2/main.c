#include "tui.h"

#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc > 1) {
    int aiuto = !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help");
    fprintf(aiuto ? stdout : stderr,
            "Uso: %s\nMonitor di processi interattivo; premi h nel programma per i comandi.\n", argv[0]);
    return aiuto ? 0 : 2;
  }
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    fprintf(stderr, "bot: serve un terminale interattivo\n");
    return 1;
  }
  setlocale(LC_CTYPE, ""); // solo LC_CTYPE: i numeri in /proc usano sempre il punto
  return tui_avvia();
}
