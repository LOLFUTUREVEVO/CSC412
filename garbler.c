#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "garbler.h"

static double lossRate = 0.0; // probability 0 to 1
static int verbose = 0;
static long pktsSeen = 0;
static long pktsDropped = 0;

void garbler_init(double lossPct, int verb) {
    lossRate = lossPct / 100.0;
    verbose = verb;
    pktsSeen = 0;
    pktsDropped = 0;
    srand((unsigned)getpid() ^ (unsigned)time(NULL)); // use diff randomized drops / run
}

bool garbler_drop(void) {
    pktsSeen++;
    if (lossRate > 0.0 && (rand() / (RAND_MAX + 1.0)) < lossRate) {
        pktsDropped++;
        if (verbose) {
            printf("      X packet lost (garbler)\n");
        }
        return true;
    }
    return false;
}

void garbler_stats(long *seen, long *dropped) {
    *seen = pktsSeen;
    *dropped = pktsDropped;
}