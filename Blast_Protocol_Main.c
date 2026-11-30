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

#define MAX_RECORDS_PER_PKT 16
#define MAX_SEGMENTS 16 // Max distinct (st_rec, end_rect) segments per packet
#define MAX_RECORD_SIZE 1024
#define DEFAULT_BLAST_SIZE 200 // Default M (200 - 10000 records per blast)
#define MAX_BLAST_SIZE 10000
#define MAX_MISS_RANGES 500 // Max missing intervals per REC_MISS packet

#define TIMEOUT_MS 500 // How long sender waits for reply before resending
#define MAX_TIMEOUTS 20 // How many back to back timeouts it before the sender gives up
#define RECV_IDLE_MS 15000 // How long the sender can be silent before the reciever gives up
#define LINGER_MS 3000 // How long the reciever stays after the last blast
#define RCVBUF_BYTES (4 * 1024 * 1024) // Big socket buffer so blasts aren't dropped by the OS

// Local testing & compiling using: gcc -DSIM_LOSS_PCT=20 ...
// Every packet the sender & reciever reads is dropped with that probability 
// TO:DO- Add actual garbler module
typedef enum {
    UNDEFINED = 0,
    RECIEVER,
    SENDER
} ProtocolEnd;

typedef struct {
    ProtocolEnd userType;
    int headerSize;
} UserConfig;

typedef void (*CommandFunc) (UserConfig *arg1, const char* arg2);

typedef struct {
	const char *name;
	CommandFunc func;
} CommandEntry;




void setUtype (UserConfig* c, const char* ut_string){
	ProtocolEnd u_type;
	if(strcmp(ut_string, "RECIEVER") == 0) {
		u_type = RECIEVER;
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

static const CommandEntry commands[] ={
	{"-t", setUtype},
	{"-type", setUtype},
	{"-s", setHsize},
	{"-size", setHsize}
};



void procCommand(UserConfig* c, const char* cmd, const char* arg);
void setupApp(char** argv, int argc, UserConfig* c);


typedef struct { // Packet sent by SENDER (initiates the transfer)
    long fileSize;
    int blockSize; // 256, 512, or 1024
    int blastSize; // M records per blast (200 - 10000)
    char filename[256];
} FILE_HDR;

typedef struct { // Packet sent by RECIEVER (are they ready to recieve?)
    int status; // 1 = all good, 0 = error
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

typedef struct { // Sender counters for throughput & loss graphs (TO-DO: need to add graphs later)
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

static bool simDrop(void) {
#ifdef SIM_LOSS_PCT
    return (rand() % 100) < SIM_LOSS_PCT;
#else
    return false;
#endif
}

static double nowMs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// Send current DATA_PKT
static void flushDataPkt(int sockfd, const struct sockaddr_in *dst, DATA_PKT *pkt,
                         int recsInPkt, int blockSize, bool isRetx, SendStats *st) {
    size_t len = offsetof(DATA_PKT, payload) + (size_t)recsInPkt * blockSize;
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
    sendto(sockfd, rm, len, 0, (const struct sockaddr *)dst, dstLen);
}

// Selection of header size is essential, and needs to be the same between both users.
int main(int argc, char** argv) {
    UserConfig conf = {UNDEFINED, 0}; // The configuration we'll use for the program.

    setupApp(argv, argc, &conf);

#ifdef SIM_LOSS_PCT
    srand((unsigned)getpid() ^ (unsigned)time(NULL));
    printf("*** Simulated packet loss ON: %d%% ***\n", SIM_LOSS_PCT);
#endif

    printf("Header Size: %d\n", conf.headerSize);
    printf("Setup Complete - BLAST Protocol initializing...\n\n");

    if(conf.userType == RECIEVER) {
        printf("User Type: RECIEVER\n");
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

        receiver_addr.sin_family = AF_INET; // Reciever's Address listens on port 8080
        receiver_addr.sin_port = htons(8080);
        receiver_addr.sin_addr.s_addr = INADDR_ANY; // Use any available network interface

        if (bind(sockfd, (const struct sockaddr *)&receiver_addr, sizeof(receiver_addr)) < 0) { // Bind socket to port (so the OS routes port 8080 traffic correctly)
            perror("Bind failed");
            exit(EXIT_FAILURE);
        }

        FILE_HDR header;
        socklen_t len = sizeof(sender_addr);
        printf("Listening on port 8080 for FILE_HDR...\n");

        ssize_t hn = recvfrom(sockfd, &header, sizeof(header), 0, (struct sockaddr *)&sender_addr, &len); // Block & Wait (sender's set up packet)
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
                     header.blastSize > 0 && header.blastSize <= MAX_BLAST_SIZE &&
                     header.filename[0] != '\0' && strchr(header.filename, '/') == NULL;

        FILE_HDR_ACK ack; // Send ACK to sender (1 is all good!)
        ack.status = hdrOk ? 1 : 0;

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
        int M = header.blastSize;
        int totalRecords = (header.fileSize + blockSize - 1) / blockSize;
        char *blastBuf = malloc((size_t)M * blockSize);
        bool *received = calloc(M, sizeof(bool));
        if (!blastBuf || !received) {
            perror("Receiver buffer allocation failed");
            fclose(outFile);
            close(sockfd);
            exit(EXIT_FAILURE);
        }
        printf("Phase 2 Receiver ready: expecting %d total records into '%s'.\n", totalRecords, outFilename);

        // Phase 2: Receive blasts
        int curSt = 1;
        int curFin = (M < totalRecords) ? M : totalRecords;
        bool lingering = false; // true when every blast is on disk (TO-DO: Phase 3, duplicate IS_BLAST_OVER?)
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

            if (n == (ssize_t)sizeof(FILE_HDR)) { // Sender never got our FILE_HDR_ACK and resent the header
                FILE_HDR_ACK again = { 1 };
                sendto(sockfd, &again, sizeof(again), 0, (const struct sockaddr *)&sender_addr, len);
                continue;
            }

            if (simDrop()) {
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
                dataPktsRecv++;
            }
            else if (rx.data.type == PKT_IS_BLAST_OVER) {
                if (n != (ssize_t)sizeof(IS_BLAST_OVER)) {
                    continue;
                }
                int qSt = rx.over.M_st;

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
                        fwrite(blastBuf, 1, (size_t)(endByte - startByte), outFile);
                        printf("Blast complete: records %d to %d written to disk.\n", curSt, curFin);

                        memset(received, 0, (size_t)M * sizeof(bool));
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

        free(blastBuf);
        free(received);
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

        struct sockaddr_in receiver_addr; // Configure Reciever's Address
        memset(&receiver_addr, 0, sizeof(receiver_addr));
        receiver_addr.sin_family = AF_INET;
        receiver_addr.sin_port = htons(8080); // Port 8080***
        receiver_addr.sin_addr.s_addr = inet_addr("127.0.0.1"); // Used localhoust to test ***

        const char *filename = "test_file.txt"; // Open file & calculate size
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
        header.blastSize = DEFAULT_BLAST_SIZE; // M records per blast
        strcpy(header.filename, "test_file.txt");

        if (header.blockSize <= 0 || header.blockSize > MAX_RECORD_SIZE || header.fileSize <= 0) {
            fprintf(stderr, "Invalid block size (%d, max %d) or empty file.\n", header.blockSize, MAX_RECORD_SIZE);
            fclose(inFile);
            close(sockfd);
            exit(EXIT_FAILURE);
        }

        // Phase 1: send FILE_HDR until FILE_HDR_ACK
        setRecvTimeout(sockfd, TIMEOUT_MS);
        FILE_HDR_ACK ack;
        bool connected = false;
        for (int attempt = 0; attempt < MAX_TIMEOUTS && !connected; attempt++) {
            printf("BLAST-ing FILE_HDR to receiver...\n"); // Send file to reciever
            sendto(sockfd, &header, sizeof(header), 0, (const struct sockaddr *)&receiver_addr, sizeof(receiver_addr));

            printf("Waiting for FILE_HDR_ACK...\n");
            ssize_t an = recvfrom(sockfd, &ack, sizeof(ack), 0, NULL, NULL);
            if (an == (ssize_t)sizeof(ack)) {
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

            // Sender Blast Buffer & Blast Loop (for Phase 2)
            int totalRecords = (header.fileSize + header.blockSize - 1) / header.blockSize;
            char *blastBuf = malloc((size_t)header.blastSize * header.blockSize);
            if (!blastBuf) {
                perror("Sender buffer allocation failed");
                fclose(inFile);
                close(sockfd);
                exit(EXIT_FAILURE);
            }

            SendStats stats = {0, 0, 0, 0};
            double transferStart = nowMs();
            bool failed = false;
            int M_st = 1;
            while (M_st <= totalRecords && !failed) {
                int M_fin = M_st + header.blastSize - 1;
                if (M_fin > totalRecords) {
                    M_fin = totalRecords;
                }
                int recordsInBlast = M_fin - M_st + 1;

                // Read up to M records from disk to blast buffer
                memset(blastBuf, 0, (size_t)header.blastSize * header.blockSize);
                fread(blastBuf, 1, (size_t)recordsInBlast * header.blockSize, inFile);

                printf("Blasting records %d to %d...\n", M_st, M_fin);
                double blastStart = nowMs();
                long retxBefore = stats.retxPkts;

                RecRange whole = { M_st, M_fin };
                sendRanges(sockfd, &receiver_addr, blastBuf, header.blockSize, M_st, &whole, 1, false, &stats);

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
                        if (simDrop()) {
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
            }
            free(blastBuf);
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
		c->userType = RECIEVER;
	if((h) == 0)
		c->headerSize = 256;
	return;
}