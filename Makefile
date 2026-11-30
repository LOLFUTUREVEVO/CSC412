all: bpcp

bpcp: Blast_Protocol_Main.c garbler.c garbler.h
	gcc -Wall -pthread Blast_Protocol_Main.c garbler.c -o bpcp

clean:
	rm -f bpcp recv_*