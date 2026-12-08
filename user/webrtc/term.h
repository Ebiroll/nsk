/* term: a shell for the viewer page over the data channel (see term.c) */
#pragma once

int      term_start(void);                          /* /dev/ttyw0 and its thread */
void     term_open(void);                           /* the page wants a shell */
void     term_input(const char *data, unsigned n);  /* keys from the page */
void     term_hangup(void);                         /* the viewer left */
unsigned term_take(char *buf, unsigned n);          /* output for the page */
int      term_ended(void);                          /* the shell ended (once) */
