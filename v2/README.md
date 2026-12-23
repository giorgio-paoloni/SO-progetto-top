# Bot v2

Riscrittura di Bot con un'interfaccia nuova. La versione originale, nella cartella
superiore, non è stata modificata.

## Compilare e avviare

Servono un compilatore C, `make` e ncurses (`libncurses-dev` su Debian/Ubuntu,
`ncurses` su Arch).

```bash
make run    # compila e avvia
make test   # test su lettura di /proc, ordinamento e segnali
```

Il terminale deve essere almeno 44x14; più è largo, più colonne compaiono.

## Comandi

| Tasto | Azione |
|---|---|
| `↑` `↓` `PagSu` `PagGiù` `Inizio` `Fine` | muovi la selezione |
| `0`-`9` | vai al processo con quel PID |
| `Invio` | dettagli del processo |
| `f` o `/` | cerca per nome, utente o PID |
| `o` / `i` | scegli / inverti l'ordinamento |
| `l` | comando completo o solo nome |
| `x` | mostra i thread del kernel |
| `k` / `t` | uccidi (SIGKILL) / termina (SIGTERM), con conferma |
| `z` / `r` | sospendi (con conferma) / riprendi |
| `s` | statistiche: storico di CPU e memoria, uso dei singoli core |
| `p` | pausa |
| `h` / `b` / `q` | aiuto / indietro / esci |

`e` c'è ancora.

## Problemi della prima versione risolti qui

- **RES mille volte troppo piccola**: il valore in KB era trattato come byte.
- **Dati sbagliati per i processi con spazi nel nome** (es. `tmux: server`): la riga di
  `/proc/[pid]/stat` era divisa sugli spazi; ora il nome si chiude all'ultima `)`.
- **CPU%** era la media dall'avvio del processo; ora è l'uso nell'ultimo secondo. 100% vale
  un core, quindi un processo con più thread può superarlo.
- **CPU totale**: mancava il tempo `nice` e il tempo `guest` era contato due volte.
- **Schermo corrotto e crash al ridimensionamento**: ncurses era chiamata dentro i signal
  handler e insieme a un altro thread. Ora c'è un solo thread e gli handler alzano solo un flag.
- **Letture fuori dai buffer** in `parse_cmdline` quando la cmdline non contiene `/`.
- **Segnale al processo sbagliato**: prima dell'invio si controlla che il PID appartenga
  ancora al processo scelto.
- **Easter egg** visibile solo avviando Bot dalla sua cartella.

## File

- `proc.c`: lettura di `/proc`, senza ncurses
- `segnali.c`: invio dei segnali con i controlli
- `tui.c`: interfaccia
- `test_proc.c`: test
