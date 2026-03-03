
#include "ipm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/time.h>
#include <time.h>

int main(int argc, char **argv)
{
	ipm_context_t *ctx;
	ipm_role_t role = IPM_ROLE_PRODUCER;
	ipm_segment_t *seg[40];
	unsigned int ts = time(NULL) - 10;
	unsigned int i, nr;
	void *data;
	
	if (argc > 1 && atoi(argv[1]) == 1)
		role = IPM_ROLE_CONSUMER;
		
	ctx = ipm_context_create("ipm-test", 65536, role);
	
	if (role == IPM_ROLE_PRODUCER) {
		printf("starting producer\n");

		ipm_try_shrink(ctx, ts);

		while (1) {
			for (i = 0; i < 20; i++) {
				seg[i] = ipm_get_writable_segment(ctx);	
				data = ipm_get_segment_data(seg[i]);
				memset(data, 0x0, 65536);
				printf("P: got writable segment %d\n", i);
				sleep(1);
			}
			
			for (i = 0; i < 20; i++) {
				ipm_make_readable_segment(ctx, seg[i]);
				printf("P: produced readable segment %d\n", i);
				sleep(1);
			}
		
			nr = ipm_try_shrink_readable(ctx, -1);
			if (nr) {
				printf("P: emergency deleted %d segments\n", nr);
			}
			
			sleep(5);
		}		
	} else {
	
		printf("starting consumer\n");
		while (1) {
			for (i = 0; i < 20; i++) {
				do {
					seg[i] = ipm_get_readable_segment(ctx);
					if (seg[i] == (void *)-ENOENT) {
						sleep(1);
					} else  {
						printf("C: got readable segment %d\n", i);
						break;
					}

				} while (seg[i] == (void *)-ENOENT);

				data = ipm_get_segment_data(seg[i]);
				memset(data, 0x0, 65536);
				ipm_release_readable_segment(ctx, seg[i]);
				printf("C: released segment %d\n", i);
			}
		}
	}
		
	return 0;
}


