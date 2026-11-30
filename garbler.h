#ifndef GARBLER_H
#define GARBLER_H

#include <stdbool.h>

// Garbler: simulates a lossy datagram network by dropping packets as they arrive
void garbler_init(double lossPct, int verbose); // lossPct from 0 to 100
bool garbler_drop(void); // once / incoming packet, true = "lost"
void garbler_stats(long *seen, long *dropped);

#endif