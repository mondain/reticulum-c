/* Turns the libloragw test double into a card for the whole program, steered through the directory
 * in FAKE_LGW_DIR: every start and send is added to `log` there, a file `dead` makes the card stop
 * answering until it is started again, and FAKE_LGW_START_FAILS=N fails the first N starts.
 * While there is a file `hang`, the next look at the card does not return; `hanging` tells that it began.
 * FAKE_LGW_TX_POLLS=N keeps each transmission going for N status reads past its air time. */
#include "fake_lgw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *dir;

static void path_of(char *out, size_t size, const char *name) { snprintf(out, size, "%s/%s", dir, name); }

static void event(const char *what) {
  char p[512];
  if (!strcmp(what, "reg")) {
    path_of(p, sizeof(p), "hang");
    while (access(p, F_OK) == 0) {
      char in[512];
      path_of(in, sizeof(in), "hanging");
      FILE *f = fopen(in, "a");
      if (f)
        fclose(f);
      usleep(100000);
    }
    path_of(p, sizeof(p), "dead");
    fake.version = access(p, F_OK) == 0 ? 255 : 103;
    return;
  }
  if (!strcmp(what, "start")) {
    char link[512];
    path_of(link, sizeof(link), "dead");
    (void)unlink(link);
    path_of(link, sizeof(link), "radio");
    path_of(p, sizeof(p), "log");
    FILE *f = fopen(p, "a");
    if (f) {
      fprintf(f, "start %s link=%d\n", fake.start_fails > 0 ? "fail" : "good", access(link, F_OK) == 0);
      fclose(f);
    }
    return;
  }
  path_of(p, sizeof(p), "log");
  FILE *f = fopen(p, "a");
  if (f) {
    fprintf(f, "%s\n", what);
    fclose(f);
  }
  if (getenv("FAKE_LGW_TX_POLLS"))
    fake.tx_busy_polls = atoi(getenv("FAKE_LGW_TX_POLLS"));
}

__attribute__((constructor)) static void setup(void) {
  fake_reset();
  dir = getenv("FAKE_LGW_DIR");
  if (!dir)
    return;
  if (getenv("FAKE_LGW_START_FAILS"))
    fake.start_fails = atoi(getenv("FAKE_LGW_START_FAILS"));
  fake_event = event;
}
