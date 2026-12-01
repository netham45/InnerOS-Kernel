// SPDX-License-Identifier: GPL-2.0
/* Build in the guest with: cc -O2 uring_mmap_probe.c -luring -o uring_mmap_probe */
#include <liburing.h>
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
	/* Exercise both the small and compound ring allocations, including the
	 * asynchronous memcg uncharge after every last ring reference is gone. */
	for (unsigned int i = 0; i < 24; i++) {
		struct io_uring ring;
		struct io_uring_sqe *sqe;
		struct io_uring_cqe *cqe;
		unsigned int entries = 8u << (2 * (i % 3));
		int ret;

		ret = io_uring_queue_init(entries, &ring, 0);
		if (ret < 0) {
			fprintf(stderr, "io_uring_queue_init(%u): %d\n", entries, ret);
			return EXIT_FAILURE;
		}
		sqe = io_uring_get_sqe(&ring);
		if (!sqe) {
			fprintf(stderr, "io_uring_get_sqe failed\n");
			io_uring_queue_exit(&ring);
			return EXIT_FAILURE;
		}
		io_uring_prep_nop(sqe);
		io_uring_sqe_set_data64(sqe, 0x12345678);
		ret = io_uring_submit_and_wait(&ring, 1);
		if (ret >= 0)
			ret = io_uring_wait_cqe(&ring, &cqe);
		if (ret < 0) {
			fprintf(stderr, "io_uring_submit/wait: %d\n", ret);
			io_uring_queue_exit(&ring);
			return EXIT_FAILURE;
		}
		ret = cqe->res;
		if (ret || io_uring_cqe_get_data64(cqe) != 0x12345678) {
			fprintf(stderr, "unexpected completion: res=%d data=%llx\n",
				ret, (unsigned long long)io_uring_cqe_get_data64(cqe));
			ret = -1;
		}
		io_uring_cqe_seen(&ring, cqe);
		io_uring_queue_exit(&ring);
		if (ret)
			return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
