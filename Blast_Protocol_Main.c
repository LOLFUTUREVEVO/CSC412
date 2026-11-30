#include <stdio.h>
#include <stdlib.h>
#include <err.h>
#include <errno.h>
#include <stddef.h> // for offsetof()
#include <stdbool.h>
#include <string.h> // for memset()
#include <time.h> // for clock_gettime()
#include <sys/socket.h> // Socket libraries
#include <sys/time.h> // for struct timeval (socket timeouts)
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h> // for disk reader & writer threads
#include "garbler.h" // Packet loss simulator (garbler.c)

#define MAX_RECORDS_PER_PKT 16
#define MAX_SEGMENTS 16 // Max distinct (st_rec, end_rect) segments per packet
#define MAX_RECORD_SIZE 1024
#define DEFAULT_BLAST_SIZE 200 // Default M (200 - 10000 records per blast)
#define MAX_BLAST_SIZE 10000
#define MIN_BLAST_SIZE 200 // Lowest M the Receiver will agree on
#define MAX_MISS_RANGES 500 // Max missing intervals per REC_MISS packet

#define TIMEOUT_MS 500 // How long sender waits for reply before resending
#define MAX_TIMEOUTS 20 // How many back to back timeouts it before the sender gives up
#define RECV_IDLE_MS 15000 // How long the sender can be silent before the Receiver gives up
#define LINGER_MS 3000 // How long the Receiver stays after the last blast
#define RCVBUF_BYTES (4 * 1024 * 1024) // Big socket buffer so blasts aren't dropped by the OS

// Packet loss is simulated by garbler.c, run both ends with -l <loss %>
// Every packet the sender & Receiver reads is dropped with that probability

typedef enum {
    UNDEFINED = 0,
    Receiver,
    SENDER
} ProtocolEnd;

typedef struct {
    ProtocolEnd userType;
    int headerSize;
    const char *ip; // Receiver IP (sender only)
    const char *file; // File to send (sender only)
    int blastSize; // Sender asks for M (this is the most M the receiver can buffer)
    double lossPct; // % Garbler loss
    int timeoutMs; // Sender timeout
    int verbose; // 1 = print every packet
} UserConfig;

typedef void (*CommandFunc) (UserConfig *arg1, const char* arg2);

typedef struct {
	const char *name;
	CommandFunc func;
} CommandEntry;




void setUtype (UserConfig* c, const char* ut_string){
	ProtocolEnd u_type;
	if(strcmp(ut_string, "Receiver") == 0 || strcmp(ut_string, "RECEIVER") == 0 || strcmp(ut_string, "RECIEVER") == 0) {
        u_type = Receiver;
    } else {
		u_type = SENDER;
	}
	c->userType = u_type;
	return;
}

void setHsize (UserConfig* c, const char* hs_string) {
	int h_size = atoi(hs_string);
	c->headerSize = h_size;
	return;
}

void setIp (UserConfig* c, const char* arg) {
	c->ip = arg;
}

void setFile (UserConfig* c, const char* arg) {
	c->file = arg;
}

void setMsize (UserConfig* c, const char* arg) {
	c->blastSize = atoi(arg);
}

void setLoss (UserConfig* c, const char* arg) {
	c->lossPct = atof(arg);
}

void setTimeout (UserConfig* c, const char* arg) {
	c->timeoutMs = atoi(arg);
}

void setVerbose (UserConfig* c, const char* arg) {
	c->verbose = atoi(arg);
}

static const CommandEntry commands[] ={
	{"-t", setUtype},
	{"-type", setUtype},
	{"-s", setHsize},
	{"-size", setHsize},
	{"-ip", setIp},
	{"-f", setFile},
	{"-file", setFile},
	{"-m", setMsize},
	{"-l", setLoss},
	{"-to", setTimeout},
	{"-v", setVerbose}
};



void procCommand(UserConfig* c, const char* cmd, const char* arg);
void setupApp(char** argv, int argc, UserConfig* c);


typedef struct { // Packet sent by SENDER (initiates the transfer)
    long fileSize;
    int blockSize; // 256, 512, or 1024
    int blastSize; // M records per blast (200 - 10000)
    char filename[256];
} FILE_HDR;

typedef struct { // Packet sent by Receiver (are they ready to recieve?)
    int status; // 1 = all good, 0 = error
    int blastSize; // M the Receiver agreed to
} FILE_HDR_ACK;

typedef enum { // Packet types and structs (for Phase 2)
    PKT_DATA = 1,
    PKT_IS_BLAST_OVER,
    PKT_REC_MISS
} PacketType;

typedef struct {
    int st_rec;
    int end_rec;
} RecRange;

typedef struct {
    PacketType type;
    int numSegments; // N >= 1
    RecRange segments[MAX_SEGMENTS];
    char payload[MAX_RECORDS_PER_PKT * MAX_RECORD_SIZE];
} DATA_PKT;

typedef struct {
    PacketType type;
    int M_st;
    int M_fin;
} IS_BLAST_OVER;

typedef struct {
    PacketType type;
    int M_st; // Which blast this reply is for
    int numRanges; // 0 = nothing missing (blast = complete)
    RecRange missing[MAX_MISS_RANGES];
} REC_MISS;

typedef struct { // Sender counters for throughput & loss graphs (see run_sweep.sh / plot_results.py)
    long dataPkts;
    long retxPkts;
    long isOverPkts;
    long timeouts;
} SendStats;

// HELPERS
static void setRecvTimeout(int sockfd, int ms) {
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static bool wasTimeout(void) {
    return errno == EAGAIN || errno == EWOULDBLOCK;
}

static double nowMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int verbose = 0; 

static void printRanges(const RecRange *r, int n) {
    printf("{");
    for (int i = 0; i < n; i++) {
        printf("%s(%d,%d)", i ? "," : "", r[i].st_rec, r[i].end_rec);
    }
    printf("}\n");
}

// Send current DATA_PKT
static void flushDataPkt(int sockfd, const struct sockaddr_in *dst, DATA_PKT *pkt,
                         int recsInPkt, int blockSize, bool isRetx, SendStats *st) {
    size_t len = offsetof(DATA_PKT, payload) + (size_t)recsInPkt * blockSize;
    if (verbose) {
        printf("  send %sDATA_PKT ", isRetx ? "(retx) " : "");
        printRanges(pkt->segments, pkt->numSegments);
    }
    sendto(sockfd, pkt, len, 0, (const struct sockaddr *)dst, sizeof(*dst));
    st->dataPkts++;
    if (isRetx) {
        st->retxPkts++;
    }
}

// Pack into DATA_PKTs & send (16 records with 16 segment cap)
static void sendRanges(int sockfd, const struct sockaddr_in *dst, const char *blastBuf,
                       int blockSize, int blastStart, const RecRange *ranges, int numRanges,
                       bool isRetx, SendStats *st) {
    DATA_PKT pkt;
    int recsInPkt = 0;
    memset(&pkt, 0, offsetof(DATA_PKT, payload));
    pkt.type = PKT_DATA;

    for (int r = 0; r < numRanges; r++) {
        int rec = ranges[r].st_rec;
        while (rec <= ranges[r].end_rec) {
            if (recsInPkt == MAX_RECORDS_PER_PKT || pkt.numSegments == MAX_SEGMENTS) {
                flushDataPkt(sockfd, dst, &pkt, recsInPkt, blockSize, isRetx, st);
                recsInPkt = 0;
                memset(&pkt, 0, offsetof(DATA_PKT, payload));
                pkt.type = PKT_DATA;
            }
            int n = MAX_RECORDS_PER_PKT - recsInPkt;
            if (n > ranges[r].end_rec - rec + 1) {
                n = ranges[r].end_rec - rec + 1;
            }
            pkt.segments[pkt.numSegments].st_rec = rec;
            pkt.segments[pkt.numSegments].end_rec = rec + n - 1;
            pkt.numSegments++;
            memcpy(pkt.payload + (size_t)recsInPkt * blockSize,
                   blastBuf + (size_t)(rec - blastStart) * blockSize, (size_t)n * blockSize);
            recsInPkt += n;
            rec += n;
        }
    }
    if (recsInPkt > 0) {
        flushDataPkt(sockfd, dst, &pkt, recsInPkt, blockSize, isRetx, st);
    }
}

// Send REC_MISS
static void sendRecMiss(int sockfd, const struct sockaddr_in *dst, socklen_t dstLen,
                        const REC_MISS *rm) {
    size_t len = offsetof(REC_MISS, missing) + (size_t)rm->numRanges * sizeof(RecRange);
    if (verbose) {
        printf("  send REC_MISS(%d) ", rm->M_st);
        printRanges(rm->missing, rm->numRanges);
    }
    sendto(sockfd, rm, len, 0, (const struct sockaddr *)dst, dstLen);
}

// ASYNC DISK I/O
#define READ_CHUNK_RECS 8 // Reader thread gives 8 records to the sender at one time

typedef struct {
    char *buf;
    int blastNo; 
    int avail; // Which records were already read from disk
    bool isFree; // true = reader may start filling it
} ReadSlot;

typedef struct {
    FILE *f;
    int blockSize;
    int M;
    int totalRecords;
} ReaderArgs;

static ReadSlot slots[2];
static pthread_mutex_t rmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rcv = PTHREAD_COND_INITIALIZER;
static bool readerStop = false;

static void *readerThread(void *arg) {
    ReaderArgs *a = (ReaderArgs *)arg;
    int nBlasts = (a->totalRecords + a->M - 1) / a->M;
    for (int b = 0; b < nBlasts; b++) {
        ReadSlot *s = &slots[b % 2];
        pthread_mutex_lock(&rmx);
        while (!s->isFree && !readerStop) {
            pthread_cond_wait(&rcv, &rmx);
        }
        if (readerStop) {
            pthread_mutex_unlock(&rmx);
            return NULL;
        }
        s->isFree = false;
        pthread_mutex_unlock(&rmx);

        memset(s->buf, 0, (size_t)a->M * a->blockSize); // Pad last records with 0s
        int recs = a->totalRecords - b * a->M;
        if (recs > a->M) {
            recs = a->M;
        }
        pthread_mutex_lock(&rmx);
        s->blastNo = b;
        s->avail = 0;
        pthread_cond_broadcast(&rcv);
        pthread_mutex_unlock(&rmx);

        int got = 0;
        while (got < recs) {
            int n = recs - got;
            if (n > READ_CHUNK_RECS) {
                n = READ_CHUNK_RECS;
            }
            fread(s->buf + (size_t)got * a->blockSize, 1, (size_t)n * a->blockSize, a->f);
            got += n;
            pthread_mutex_lock(&rmx);
            s->avail = got; // Let the sender know the records can be sent
            pthread_cond_broadcast(&rcv);
            pthread_mutex_unlock(&rmx);
        }
    }
    return NULL;
}

#define WB_FREE 0 // Main thread
#define WB_PENDING 1 // Blast finished? now writer thread takes over

typedef struct {
    char *buf;
    long bytes; // How many bytes of blast goes to file 
    int state;
} WriteBuf;

static WriteBuf wbufs[2];
static pthread_mutex_t wmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wcv = PTHREAD_COND_INITIALIZER;
static bool writerDone = false;
static long blastsWritten = 0;

static void *writerThread(void *arg) {
    FILE *f = (FILE *)arg;
    int i = 0; // Alternate blasts between two buffers to make sure they are in order
    while (true) {
        pthread_mutex_lock(&wmx);
        while (wbufs[i].state != WB_PENDING && !writerDone) {
            pthread_cond_wait(&wcv, &wmx);
        }
        if (wbufs[i].state != WB_PENDING) { 
            pthread_mutex_unlock(&wmx);
            break;
        }
        pthread_mutex_unlock(&wmx);

        fwrite(wbufs[i].buf, 1, (size_t)wbufs[i].bytes, f);

        pthread_mutex_lock(&wmx);
        wbufs[i].state = WB_FREE;
        blastsWritten++;
        pthread_cond_broadcast(&wcv);
        pthread_mutex_unlock(&wmx);
        i ^= 1;
    }
    return NULL;
}

// Selection of header size is essential, and needs to be the same between both users.
int main(int argc, char** argv) {
    UserConfig conf = {UNDEFINED, 0}; // The configuration we'll use for the program.

    setupApp(argv, argc, &conf);

    verbose = conf.verbose;
    garbler_init(conf.lossPct, conf.verbose);
    if (conf.lossPct > 0) {
        printf("*** Simulated packet loss ON: %.1f%% ***\n", conf.lossPct);
    }

    printf("Header Size: %d\n", conf.headerSize);
    printf("Setup Complete - BLAST Protocol initializing...\n\n");

    if(conf.userType == Receiver) {
        printf("User Type: Receiver\n");
        int sockfd = socket(AF_INET, SOCK_DGRAM, 0); // Create UDP socket
        if (sockfd < 0) {
            perror("Socket creation failed");
            exit(EXIT_FAILURE);
        }

        int rcvbuf = RCVBUF_BYTES;
        setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

        struct sockaddr_in receiver_addr, sender_addr;
        memset(&receiver_addr, 0, sizeof(receiver_addr));
        memset(&sender_addr, 0, sizeof(sender_addr));

        receiver_addr.sin_family = AF_INET; // Receiver's Address listens on port 8080
        receiver_addr.sin_port = htons(8080);
        receiver_addr.sin_addr.s_addr = INADDR_ANY; // Use any available network interface

        if (bind(sockfd, (const struct sockaddr *)&receiver_addr, sizeof(receiver_addr)) < 0) { // Bind socket to port (so the OS routes port 8080 traffic correctly)
            perror("Bind failed");
            exit(EXIT_FAILURE);
        }

        FILE_HDR header;
        socklen_t len = sizeof(sender_addr);
        printf("Listening on port 8080 for FILE_HDR...\n");

        ssize_t hn;
        do { // Block & Wait (sender's set up packet), garbled FILE_HDRs are ignored (sender will resend)
            hn = recvfrom(sockfd, &header, sizeof(header), 0, (struct sockaddr *)&sender_addr, &len);
        } while (hn == (ssize_t)sizeof(header) && garbler_drop());
        if (hn != (ssize_t)sizeof(header)) {
            fprintf(stderr, "Bad FILE_HDR (got %zd bytes)\n", hn);
            close(sockfd);
            exit(EXIT_FAILURE);
        }
        header.filename[sizeof(header.filename) - 1] = '\0';

        printf("FILE_HDR received!\n");
        printf("  -> Filename: %s\n", header.filename);
        printf("  -> File Size: %ld bytes\n", header.fileSize);
        printf("  -> Block Size: %d bytes\n", header.blockSize);
        printf("  -> Blast Size (M): %d records\n", header.blastSize);

        bool hdrOk = header.fileSize > 0 &&
                     header.blockSize > 0 && header.blockSize <= MAX_RECORD_SIZE &&
                     header.blastSize > 0 &&
                     header.filename[0] != '\0' && strchr(header.filename, '/') == NULL;

        // Negotiate M: <= -m, between 200-10000
        int agreedM = header.blastSize;
        if (agreedM > conf.blastSize) {
            agreedM = conf.blastSize;
        }
        if (agreedM < MIN_BLAST_SIZE) {
            agreedM = MIN_BLAST_SIZE;
        }
        if (agreedM > MAX_BLAST_SIZE) {
            agreedM = MAX_BLAST_SIZE;
        }
        printf("  -> Agreed Blast Size (M): %d records\n", agreedM);

        FILE_HDR_ACK ack; // Send ACK to sender (1 is all good!)
        ack.status = hdrOk ? 1 : 0;
        ack.blastSize = hdrOk ? agreedM : 0;

        printf("Sending FILE_HDR_ACK back to sender...\n");
        sendto(sockfd, &ack, sizeof(ack), 0, (const struct sockaddr *)&sender_addr, len);

        if (!hdrOk) {
            fprintf(stderr, "Rejected FILE_HDR (invalid fields).\n");
            close(sockfd);
            exit(EXIT_FAILURE);
        }

        printf("Phase 1 connection established.\n");

        // Receiver File I/O & Blast Buffer setup (for Phase 2)
        char outFilename[300];
        snprintf(outFilename, sizeof(outFilename), "recv_%s", header.filename); // Prefix to prevent overwriting local test file
        FILE *outFile = fopen(outFilename, "wb");
        if (!outFile) {
            perror("Failed to create output file");
            close(sockfd);
            exit(EXIT_FAILURE);
        }

        int blockSize = header.blockSize;
        int M = agreedM;
        int totalRecords = (header.fileSize + blockSize - 1) / blockSize;
        char *blastBufs[2] = { malloc((size_t)M * blockSize), malloc((size_t)M * blockSize) }; // one buffer fills from network, other writes to disk
        bool *receivedSets[2] = { calloc(M, sizeof(bool)), calloc(M, sizeof(bool)) };
        if (!blastBufs[0] || !blastBufs[1] || !receivedSets[0] || !receivedSets[1]) {
            perror("Receiver buffer allocation failed");
            fclose(outFile);
            close(sockfd);
            exit(EXIT_FAILURE);
        }
        char *blastBuf = blastBufs[0]; 
        bool *received = receivedSets[0];
        int cur = 0;
        wbufs[0].buf = blastBufs[0];
        wbufs[1].buf = blastBufs[1];
        pthread_t writer;
        pthread_create(&writer, NULL, writerThread, outFile);
        printf("Phase 2 Receiver ready: expecting %d total records into '%s'.\n", totalRecords, outFilename);

        // Phase 2: Receive blasts
        int curSt = 1;
        int curFin = (M < totalRecords) ? M : totalRecords;
        bool lingering = false; // true when every blast is on disk (stays up to answer duplicate IS_BLAST_OVER)
        bool complete = false;
        long dataPktsRecv = 0, missReplies = 0;

        union {
            DATA_PKT data;
            IS_BLAST_OVER over;
        } rx;

        setRecvTimeout(sockfd, RECV_IDLE_MS);

        while (true) {
            len = sizeof(sender_addr);
            ssize_t n = recvfrom(sockfd, &rx, sizeof(rx), 0, (struct sockaddr *)&sender_addr, &len);
            if (n < 0) {
                if (wasTimeout()) {
                    if (lingering) { 
                        complete = true;
                    } else {
                        fprintf(stderr, "Receiver timed out waiting for the sender.\n");
                    }
                } else {
                    perror("recvfrom failed");
                }
                break;
            }

            if (garbler_drop()) {
                continue;
            }

            if (n == (ssize_t)sizeof(FILE_HDR)) { // Sender never got our FILE_HDR_ACK and resent the header
                FILE_HDR_ACK again = { 1, M };
                sendto(sockfd, &again, sizeof(again), 0, (const struct sockaddr *)&sender_addr, len);
                continue;
            }

            if (n < (ssize_t)sizeof(PacketType)) {
                continue;
            }

            if (rx.data.type == PKT_DATA) {
                if (n < (ssize_t)offsetof(DATA_PKT, payload)) {
                    continue;
                }
                int ns = rx.data.numSegments;
                if (ns < 1 || ns > MAX_SEGMENTS) {
                    continue;
                }

                // Validate segments before touching buffers
                int totalRecs = 0;
                bool ok = true;
                for (int s = 0; s < ns; s++) {
                    int st = rx.data.segments[s].st_rec;
                    int en = rx.data.segments[s].end_rec;
                    if (st < curSt || en > curFin || en < st) { // Not in current blast 
                        ok = false;
                        break;
                    }
                    totalRecs += en - st + 1;
                }
                if (!ok || totalRecs > MAX_RECORDS_PER_PKT ||
                    n < (ssize_t)(offsetof(DATA_PKT, payload) + (size_t)totalRecs * blockSize)) {
                    continue;
                }

                // Unpack if segements are in correct order
                size_t off = 0;
                for (int s = 0; s < ns; s++) {
                    for (int rec = rx.data.segments[s].st_rec; rec <= rx.data.segments[s].end_rec; rec++) {
                        memcpy(blastBuf + (size_t)(rec - curSt) * blockSize, rx.data.payload + off, blockSize);
                        received[rec - curSt] = true;
                        off += blockSize;
                    }
                }
                if (verbose) {
                    printf("  recv DATA_PKT ");
                    printRanges(rx.data.segments, ns);
                }
                dataPktsRecv++;
            }
            else if (rx.data.type == PKT_IS_BLAST_OVER) {
                if (n != (ssize_t)sizeof(IS_BLAST_OVER)) {
                    continue;
                }
                int qSt = rx.over.M_st;
                if (verbose) {
                    printf("  recv IS_BLAST_OVER(%d,%d)\n", qSt, rx.over.M_fin);
                }

                REC_MISS rm;
                memset(&rm, 0, offsetof(REC_MISS, missing));
                rm.type = PKT_REC_MISS;
                rm.M_st = qSt;
                rm.numRanges = 0;

                if (qSt < curSt) {
                    sendRecMiss(sockfd, &sender_addr, len, &rm);
                    missReplies++;
                }
                else if (qSt == curSt && !lingering) {
                    // Get missing intervals from current blast
                    int cnt = curFin - curSt + 1;
                    int i = 0;
                    while (i < cnt && rm.numRanges < MAX_MISS_RANGES) {
                        if (!received[i]) {
                            int j = i;
                            while (j + 1 < cnt && !received[j + 1]) {
                                j++;
                            }
                            rm.missing[rm.numRanges].st_rec = curSt + i;
                            rm.missing[rm.numRanges].end_rec = curSt + j;
                            rm.numRanges++;
                            i = j + 1;
                        } else {
                            i++;
                        }
                    }

                    if (rm.numRanges == 0) { // Flush blast to disk since it is complete
                        long startByte = (long)(curSt - 1) * blockSize;
                        long endByte = (long)curFin * blockSize;
                        if (endByte > header.fileSize) {
                            endByte = header.fileSize;
                        } 
                        pthread_mutex_lock(&wmx); // Writer thread takes over
                        wbufs[cur].bytes = endByte - startByte;
                        wbufs[cur].state = WB_PENDING;
                        pthread_cond_broadcast(&wcv);
                        pthread_mutex_unlock(&wmx);
                        printf("Blast complete: records %d to %d written to disk.\n", curSt, curFin);

                        memset(received, 0, (size_t)M * sizeof(bool));
                        cur ^= 1; // Switch to other buffer (wait if needed)
                        pthread_mutex_lock(&wmx);
                        while (wbufs[cur].state != WB_FREE) {
                            pthread_cond_wait(&wcv, &wmx);
                        }
                        pthread_mutex_unlock(&wmx);
                        blastBuf = blastBufs[cur];
                        received = receivedSets[cur];
                        curSt = curFin + 1;
                        if (curSt > totalRecords) { // Last blast!
                            lingering = true;
                            curFin = 0;
                            setRecvTimeout(sockfd, LINGER_MS);
                        } else {
                            curFin = curSt + M - 1;
                            if (curFin > totalRecords) {
                                curFin = totalRecords;
                            }
                        }
                    }
                    sendRecMiss(sockfd, &sender_addr, len, &rm);
                    missReplies++;
                } // since the sender advances after an empty REC_MISS, qSt > curSt won't occur
            }
        }

        if (complete) {
            printf("Phase 2 Receiver finished: %d records received (%ld DATA_PKTs, %ld REC_MISS replies).\n",
                   totalRecords, dataPktsRecv, missReplies);
        }
        long gSeen, gDropped;
        garbler_stats(&gSeen, &gDropped);
        printf("Receiver garbler: %ld packets arrived, %ld dropped\n", gSeen, gDropped);

        pthread_mutex_lock(&wmx); // Let the writer thread finish what is queued, then stop it
        writerDone = true;
        pthread_cond_broadcast(&wcv);
        pthread_mutex_unlock(&wmx);
        pthread_join(writer, NULL);
        printf("Disk writer thread finished: %ld blasts written to disk.\n", blastsWritten);

        free(blastBufs[0]);
        free(blastBufs[1]);
        free(receivedSets[0]);
        free(receivedSets[1]);
        fclose(outFile);

        close(sockfd);
        return complete ? 0 : 1;
    }

    else {
        printf("User Type: SENDER\n");

        // Create UDP socket
        int sockfd = socket(AF_INET, SOCK_DGRAM, 0); // AF_INET = IPv4, SOCK_DGRAM = UDP
        if (sockfd < 0) {
            perror("Socket creation failed");
            exit(EXIT_FAILURE);
        }

        struct sockaddr_in receiver_addr; // Configure Receiver's Address
        memset(&receiver_addr, 0, sizeof(receiver_addr));
        receiver_addr.sin_family = AF_INET;
        receiver_addr.sin_port = htons(8080); // Port 8080***
        receiver_addr.sin_addr.s_addr = inet_addr(conf.ip); // Used localhoust to test ***

        const char *filename = conf.file; // Open file & calculate size
        FILE *inFile = fopen(filename, "rb");
        if (!inFile) {
            perror("Failed to open input file (create test_file.txt first)");
            close(sockfd);
            exit(EXIT_FAILURE);
        }
        fseek(inFile, 0, SEEK_END);
        long actualFileSize = ftell(inFile);
        rewind(inFile);

        FILE_HDR header;
        memset(&header, 0, sizeof(header));
        header.fileSize = actualFileSize; // (Original test was 1 MB)
        header.blockSize = conf.headerSize; // 256
        header.blastSize = conf.blastSize; // M records per blast (the Receiver may lower it)
        const char *baseName = strrchr(filename, '/'); // Name (without folders)
        snprintf(header.filename, sizeof(header.filename), "%s", baseName ? baseName + 1 : filename);

        if (header.blockSize <= 0 || header.blockSize > MAX_RECORD_SIZE || header.fileSize <= 0) {
            fprintf(stderr, "Invalid block size (%d, max %d) or empty file.\n", header.blockSize, MAX_RECORD_SIZE);
            fclose(inFile);
            close(sockfd);
            exit(EXIT_FAILURE);
        }

        // Phase 1: send FILE_HDR until FILE_HDR_ACK
        setRecvTimeout(sockfd, conf.timeoutMs);
        FILE_HDR_ACK ack;
        bool connected = false;
        for (int attempt = 0; attempt < MAX_TIMEOUTS && !connected; attempt++) {
            printf("BLAST-ing FILE_HDR to receiver...\n"); // Send file to Receiver
            sendto(sockfd, &header, sizeof(header), 0, (const struct sockaddr *)&receiver_addr, sizeof(receiver_addr));

            printf("Waiting for FILE_HDR_ACK...\n");
            ssize_t an = recvfrom(sockfd, &ack, sizeof(ack), 0, NULL, NULL);
            if (an == (ssize_t)sizeof(ack) && !garbler_drop()) {
                connected = true;
            }
        }
        if (!connected) {
            fprintf(stderr, "No FILE_HDR_ACK from receiver, giving up.\n");
            fclose(inFile);
            close(sockfd);
            exit(EXIT_FAILURE);
        }

        if (ack.status == 1) {
            printf("FILE_HDR_ACK received! Phase 1 connection established.\n");

            header.blastSize = ack.blastSize; // Use negotiated M
            if (header.blastSize < MIN_BLAST_SIZE || header.blastSize > MAX_BLAST_SIZE) {
                fprintf(stderr, "Receiver sent a bad M (%d).\n", header.blastSize);
                fclose(inFile);
                close(sockfd);
                return 1;
            }
            printf("Agreed Blast Size (M): %d records\n", header.blastSize);

            // Sender Blast Buffer & Blast Loop (for Phase 2)
            int totalRecords = (header.fileSize + header.blockSize - 1) / header.blockSize;
            char *blastBuf; 
            slots[0].buf = malloc((size_t)header.blastSize * header.blockSize);
            slots[1].buf = malloc((size_t)header.blastSize * header.blockSize);
            if (!slots[0].buf || !slots[1].buf) {
                perror("Sender buffer allocation failed");
                fclose(inFile);
                close(sockfd);
                exit(EXIT_FAILURE);
            }

            SendStats stats = {0, 0, 0, 0};
            for (int i = 0; i < 2; i++) {
                slots[i].blastNo = -1;
                slots[i].isFree = true;
            }
            ReaderArgs rargs = { inFile, header.blockSize, header.blastSize, totalRecords };
            pthread_t reader; 
            pthread_create(&reader, NULL, readerThread, &rargs);
            double transferStart = nowMs();
            bool failed = false;
            int M_st = 1;
            while (M_st <= totalRecords && !failed) {
                int M_fin = M_st + header.blastSize - 1;
                if (M_fin > totalRecords) {
                    M_fin = totalRecords;
                }
                int recordsInBlast = M_fin - M_st + 1;

                // Reader thread reads records in current blast from disk to blast buffer
                int blastNo = (M_st - 1) / header.blastSize;
                ReadSlot *slot = &slots[blastNo % 2];
                pthread_mutex_lock(&rmx);
                while (slot->blastNo != blastNo) {
                    pthread_cond_wait(&rcv, &rmx);
                }
                pthread_mutex_unlock(&rmx);
                blastBuf = slot->buf;

                printf("Blasting records %d to %d...\n", M_st, M_fin);
                double blastStart = nowMs();
                long retxBefore = stats.retxPkts;

                int sent = 0; // Send records that the reader has ready 
                while (sent < recordsInBlast) {
                    pthread_mutex_lock(&rmx);
                    while (slot->avail <= sent) {
                        pthread_cond_wait(&rcv, &rmx);
                    }
                    int ready = slot->avail;
                    pthread_mutex_unlock(&rmx);
                    RecRange part = { M_st + sent, M_st + ready - 1 };
                    sendRanges(sockfd, &receiver_addr, blastBuf, header.blockSize, M_st, &part, 1, false, &stats);
                    sent = ready;
                }

                // is blast over? -> get REC_MISS and resend missing until nothing is missing
                int timeouts = 0;
                int rounds = 0;
                while (true) {
                    IS_BLAST_OVER q;
                    memset(&q, 0, sizeof(q));
                    q.type = PKT_IS_BLAST_OVER;
                    q.M_st = M_st;
                    q.M_fin = M_fin;
                    sendto(sockfd, &q, sizeof(q), 0, (const struct sockaddr *)&receiver_addr, sizeof(receiver_addr));
                    stats.isOverPkts++;
                    if (verbose) {
                        printf("  send IS_BLAST_OVER(%d,%d)\n", M_st, M_fin);
                    }

                    REC_MISS rm;
                    bool gotReply = false;
                    bool hardError = false;
                    while (!gotReply) {
                        ssize_t n = recvfrom(sockfd, &rm, sizeof(rm), 0, NULL, NULL);
                        if (n < 0) {
                            if (!wasTimeout()) {
                                perror("recvfrom failed");
                                hardError = true;
                            }
                            break;
                        }
                        if (garbler_drop()) {
                            continue;
                        }
                        if (n < (ssize_t)offsetof(REC_MISS, missing) || rm.type != PKT_REC_MISS ||
                            rm.M_st != M_st || rm.numRanges < 0 || rm.numRanges > MAX_MISS_RANGES ||
                            n < (ssize_t)(offsetof(REC_MISS, missing) + (size_t)rm.numRanges * sizeof(RecRange))) {
                            continue;
                        }
                        bool rangesOk = true;
                        for (int i = 0; i < rm.numRanges; i++) {
                            if (rm.missing[i].st_rec < M_st || rm.missing[i].end_rec > M_fin ||
                                rm.missing[i].end_rec < rm.missing[i].st_rec) {
                                rangesOk = false;
                                break;
                            }
                        }
                        if (rangesOk) {
                            if (verbose) {
                                printf("  recv REC_MISS(%d) ", rm.M_st);
                                printRanges(rm.missing, rm.numRanges);
                            }
                            gotReply = true;
                        }
                    }

                    if (hardError) {
                        failed = true;
                        break;
                    }
                    if (!gotReply) { // Timeout
                        stats.timeouts++;
                        if (++timeouts > MAX_TIMEOUTS) {
                            fprintf(stderr, "Receiver stopped answering, giving up.\n");
                            failed = true;
                            break;
                        }
                        continue;
                    }

                    timeouts = 0;
                    if (rm.numRanges == 0) { // Entire blast recieved successfully 
                        break;
                    }

                    rounds++;
                    printf("  REC_MISS: %d missing range(s), retransmitting...\n", rm.numRanges);
                    sendRanges(sockfd, &receiver_addr, blastBuf, header.blockSize, M_st, rm.missing, rm.numRanges, true, &stats);
                }

                pthread_mutex_lock(&rmx); // Reader thread can reuse buffer when blast is finished
                slot->isFree = true;
                pthread_cond_broadcast(&rcv);
                pthread_mutex_unlock(&rmx);

                if (!failed) {
                    printf("  Blast %d-%d done in %.1f ms (%d retransmit round(s), %ld retransmitted DATA_PKTs).\n",
                           M_st, M_fin, nowMs() - blastStart, rounds, stats.retxPkts - retxBefore);
                }
                M_st = M_fin + 1;
            }

            if (!failed) {
                double elapsedMs = nowMs() - transferStart;
                double mbps = (header.fileSize * 8.0) / (elapsedMs / 1000.0) / 1e6;
                printf("Phase 2 Sender finished: %d total records delivered.\n", totalRecords);
                printf("  Time: %.1f ms | Throughput: %.2f Mbps\n", elapsedMs, mbps);
                printf("  DATA_PKTs sent: %ld (retransmitted: %ld) | IS_BLAST_OVER sent: %ld | timeouts: %ld\n",
                       stats.dataPkts, stats.retxPkts, stats.isOverPkts, stats.timeouts);
                long gSeen, gDropped;
                garbler_stats(&gSeen, &gDropped);
                printf("Sender garbler: %ld packets arrived, %ld dropped\n", gSeen, gDropped);
            }
            pthread_mutex_lock(&rmx); // Stop reader thread
            readerStop = true;
            pthread_cond_broadcast(&rcv);
            pthread_mutex_unlock(&rmx);
            pthread_join(reader, NULL);
            free(slots[0].buf);
            free(slots[1].buf);
            fclose(inFile);
            close(sockfd);
            return failed ? 1 : 0;
        } else {
            fprintf(stderr, "Receiver rejected FILE_HDR (status 0).\n");
        }

        fclose(inFile);
        close(sockfd);
        return 1;
    }

    return 0;
}

void procCommand(UserConfig* c, const char* cmd, const char* arg) {
	bool ran = false;
	for(int i = 0; i <(sizeof(commands)/sizeof(commands[0])); i++) {
		if(strcmp(cmd, commands[i].name) == 0){
			commands[i].func(c, arg);
			ran = true;
		} else
			continue;
	}

	if(!ran)
		warn("FLAG: %s, NOT VALID, USING DEFAULT VALUE FOR FLAG",cmd );
	return;
}

void setupApp(char** argv, int argc, UserConfig* c) {
	for(int i = 1; i < argc; ++i) {
		if((i + 1) >= ( argc )  ) {
			continue;
		} else {
			procCommand(c, argv[i], argv[i + 1]);
			++i;
		}
	}

	ProtocolEnd p = (*c).userType;
	int h = (*c).headerSize;
	if((p) == UNDEFINED)
		c->userType = Receiver;
	if((h) == 0)
		c->headerSize = 256;
	if(c->ip == NULL)
		c->ip = "127.0.0.1";
	if(c->file == NULL)
		c->file = "test_file.txt";
	if(c->blastSize == 0)
		c->blastSize = (c->userType == Receiver) ? MAX_BLAST_SIZE : DEFAULT_BLAST_SIZE;
	if(c->timeoutMs == 0)
		c->timeoutMs = TIMEOUT_MS;
	return;
}