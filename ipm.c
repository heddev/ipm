
#include "private.h"
#include "ipm.h"

static void ipm_list_print(struct ipm_manager *ipm, struct ipm_list_head *head)
{
	struct ipm_segment *seg;

	printf("->>> list print %p\n", head);

	ipm_list_for_each_entry(ipm, seg, head)
		ipm_list_head_print(ipm, &seg->link);			

	printf("->>> end print %p\n", head);
}

void ipm_print_readable_segments(struct ipm_manager *ipm)
{
	ipm_list_print(ipm, ipm->writable.list);
}

void ipm_print_writable_segments(struct ipm_manager *ipm)
{
	ipm_list_print(ipm, ipm->writable.list);
}

void ipm_print_available_segments(struct ipm_manager *ipm)
{
	ipm_list_print(ipm, ipm->writable.list);
}



static inline int ipm_segments_lock(struct ipm_segments *segs)
{
	int err = pthread_mutex_lock(&segs->lock);
	if (unlikely(err == EOWNERDEAD)) {
		err = pthread_mutex_consistent(&segs->lock);
		if (IS_ERR_VALUE(err))
			err = ERR_FROM_ERRNO();
	}

	return err;
}

static inline int ipm_segments_unlock(struct ipm_segments *segs)
{
	return pthread_mutex_unlock(&segs->lock);
}

static inline int ipm_control_segment_loaded(struct ipm_context *ctx, 
						struct ipm_segment *seg)
{
	return (ctx->map[seg->cseg_id].flags & IPM_SEG_LOADED);
}

static inline void ipm_control_segment_set_loaded(struct ipm_context *ctx, 
						struct ipm_segment *seg)
{
	ctx->map[seg->cseg_id].flags |= IPM_SEG_LOADED;
}

static inline void ipm_control_segment_clear_loaded(struct ipm_context *ctx, 
						struct ipm_segment *seg)
{
	ctx->map[seg->cseg_id].flags &= ~IPM_SEG_LOADED;
}

static inline unsigned long ipm_data_segment_loaded(struct ipm_context *ctx, 
					struct ipm_segment *seg)
{
	struct ipm_segment_flags *cflags = ctx->map + seg->cseg_id;
	unsigned long *bmap;
	
	if (unlikely(!cflags->map))
		return 0;

	bmap = cflags->map + (seg->dseg_id >> 6);
	return (__atomic_load_n(bmap, __ATOMIC_SEQ_CST) &
			(1UL << (seg->dseg_id & 0x3F)));	
}

static inline int ipm_data_segment_set_loaded(struct ipm_context *ctx, 
					struct ipm_segment *seg)
{
	struct ipm_segment_flags *cflags = ctx->map + seg->cseg_id;
	unsigned long *bmap;
	int err = 0;
	
	if (unlikely(!cflags->map)) {
		cflags->map = calloc(DSEG_PER_CSEG >> 6, sizeof(unsigned long));
		if (unlikely(!cflags->map)) {
			err = ERR_FROM_ERRNO();
			goto out_fail;
		}
	}		

	bmap = cflags->map + (seg->dseg_id >> 6);
	__atomic_fetch_or(bmap, (1UL << (seg->dseg_id & 0x3F)),
					__ATOMIC_SEQ_CST);	

	printf("set seg %d:%d mmap-ed\n", seg->cseg_id, seg->dseg_id);

out_fail:
	return err;
}

static inline void ipm_data_segment_clear_loaded(struct ipm_context *ctx, 
					struct ipm_segment *seg)
{
	struct ipm_segment_flags *cflags = ctx->map + seg->cseg_id;
	unsigned long *bmap;
	if (unlikely(!cflags->map))
		return;

	bmap = cflags->map + (seg->dseg_id >> 6);
	__atomic_fetch_or(bmap, ~(1UL << (seg->dseg_id & 0x3F)),
					__ATOMIC_SEQ_CST);	
#if 0
	printf("clear seg %d:%d mmap-ed\n", seg->cseg_id, seg->dseg_id);
#endif
}

#ifdef IPM_USE_AVAILABLE_MEMORY
static unsigned long system_memory_available(void)
{
	unsigned long num_pages = sysconf(_SC_PHYS_PAGES);
	if (IS_ERR_VALUE(num_pages))
		return ERR_FROM_ERRNO();
		
	unsigned long page_size = sysconf(_SC_PAGE_SIZE);
	if (IS_ERR_VALUE(page_size))
		return ERR_FROM_ERRNO();
		
	return (num_pages * page_size);
}
#endif

static int ipm_manager_create_segment(struct ipm_segment_request *req)
{
	long flags;
	int fd, err;
	void *addr;
	
	fd = shm_open(req->path, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
	if (IS_ERR_VALUE(fd)) {
		if (likely(errno == EEXIST)) {
			fd = shm_open(req->path, O_RDWR, S_IRUSR | S_IWUSR);
			if (IS_ERR_VALUE(fd)) {
				fprintf(stderr, "Failed to open shared "
						"memory segment %s: %s\n",
						req->path, strerror(errno));
				goto out_fail;
			}
			
			req->created = 0;
			
		} else {
			fprintf(stderr, "Failed to create shared "
					"memory segment %s: %s\n",
					req->path, strerror(errno));

			goto out_fail;
		}
	} else {
		req->created = 1;
		err = ftruncate(fd, req->size);
		if (IS_ERR_VALUE(err))
			goto out_close_shm;
	}

	flags = 0;
	if (req->addr)
		flags = MAP_FIXED;
		
	addr = mmap(req->addr, req->size, PROT_READ | PROT_WRITE,
						MAP_SHARED | flags, fd, 0);						
	if (IS_ERR(addr)) {
		printf("mmap failed %p\n", addr);
		goto out_close_shm;
	}
	
	/* we do not need an open file descriptor post mmap() */
	close(fd);

	/* Address maybe already in use, cannot avoid page faults for this segment  */
	if (unlikely(req->addr && addr != req->addr))
		printf(" WARN: address %p was not available, got %p ?!\n", req->addr, addr);

	printf("mapped: %s at %p\n", req->path, addr);
	req->addr = addr;

	return 0;
		
out_close_shm:
	close(fd);
	shm_unlink(req->path);
out_fail:
	return -errno;
}

static int __ipm_manager_create_control_segment(struct ipm_context *ctx,
					struct ipm_manager *ipm,
					struct ipm_segment *seg)
{
	struct ipm_segment_request req;
	char *path;
	int err;
	
	if (unlikely(ipm_control_segment_loaded(ctx, seg))) {
		err = 0;
		goto out_fail;
	}
			
	err = asprintf(&path, "%s-control-%u", ipm->prefix, seg->dseg_id);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	req.addr = seg->addr;
	req.size = ipm->cseg_size;
	req.path = path;

	err = ipm_manager_create_segment(&req);
	if (IS_ERR_VALUE(err))
		goto out_free_path;
		
	seg->addr = req.addr;

	ipm_control_segment_set_loaded(ctx, seg);
	
out_free_path:
	free(path);
out_fail:
	return err;
}

static int __ipm_manager_create_data_segment(struct ipm_context *ctx,
					struct ipm_manager *ipm,
					struct ipm_segment *seg)
{
	struct ipm_segment_request req;
	char *path;
	int err;
	
	if (likely(ipm_data_segment_loaded(ctx, seg))) {
#if 0
		printf("seg %d:%d already mmap-ed\n", seg->cseg_id, seg->dseg_id);
#endif
		err = 0;
		goto out_fail;
	}

	err = asprintf(&path, "%s-data-%u-%u", ipm->prefix, seg->cseg_id,
						seg->dseg_id);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	req.addr = seg->addr;
	req.size = ipm->dseg_size;
	req.path = path;

	err = ipm_manager_create_segment(&req);	
	if (IS_ERR_VALUE(err))
		goto out_free_path;

	seg->addr = req.addr;	
	ipm_data_segment_set_loaded(ctx, seg);	
out_free_path:
	free(path);
out_fail:
	return err;
}

static struct ipm_segment *ipm_manager_create_control_segment(struct ipm_context *ctx,
							struct ipm_manager *ipm)
{
	struct ipm_segment *cseg = ERR_PTR(-ENOSPC);
	unsigned int i;
	int err;
	
	if (likely(ipm->cseg_cursor < ipm->cseg_max))
		cseg = ipm->segs + ipm->cseg_cursor++;

	if (IS_ERR(cseg))
		goto out_fail;
	
	err = __ipm_manager_create_control_segment(ctx, ipm, cseg);
	if (IS_ERR_VALUE(err)) {
		--ipm->cseg_cursor;
		cseg = ERR_CAST_VALUE(err);
	}
	
	cseg->cursor = 0;
	
	for (i = 0; i < DSEG_PER_CSEG; i++) {
		struct ipm_segment *dseg = cseg->segs + i;
		dseg->dseg_id = i;
		dseg->cseg_id = cseg->dseg_id;	
		dseg->flags = 0;
		
		IPM_INIT_LIST_HEAD(&dseg->link, dseg->index);
	}

out_fail:	
	return cseg;
}

static struct ipm_segment *__ipm_manager_alloc_data_segment(struct ipm_context *ctx,
							struct ipm_manager *ipm)
{
	struct ipm_segment *cseg, *dseg;
	struct ipm_control *ctrl;

	ctrl = &ipm->control;
	/* Slow-ish path, check control segments */		
	pthread_mutex_lock(&ctrl->lock);		
	cseg = ctrl->segment;

	if (unlikely(!cseg || cseg->cursor == DSEG_PER_CSEG)) {
		cseg = ipm_manager_create_control_segment(ctx, ipm);
		if (IS_ERR(cseg)) {
			dseg = cseg;
			goto out_fail;
		}
		
		ctrl->segment = cseg;
	}

	dseg = cseg->segs + cseg->cursor++;

out_fail:
	pthread_mutex_unlock(&ctrl->lock);			
	return dseg;
}

static struct ipm_manager *ipm_manager_create_master_segment(const char *name,
						unsigned int nr_cseg,
						unsigned int mseg_size,
						unsigned int dseg_size,
						void *addr)
{
	struct ipm_manager *ipm;
	struct ipm_segment_request req;
	unsigned int i;
	char *path;
	int err;
	
	err = asprintf(&path, "%s-master", name);
	if (IS_ERR_VALUE(err))
		return ERR_CAST_VALUE(err);

	req.addr = addr;
	req.size = mseg_size;
	req.path = path;

	err = ipm_manager_create_segment(&req);
	if (IS_ERR_VALUE(err)) {
		free(path);
		return ERR_CAST_VALUE(err);
	}
	
	ipm = (struct ipm_manager *)req.addr;
	if (req.created) {
		/* new master segment, zero it out and set limits and sizes */
		memset((void *)req.addr, 0x0, mseg_size);

		ipm->cseg_size = ALIGN((DSEG_PER_CSEG * sizeof(struct ipm_segment)), PAGE_SIZE);
		ipm->dseg_size = dseg_size;
		ipm->mseg_size = mseg_size;
		ipm->cseg_max = nr_cseg;
		
		memcpy(ipm->prefix, name, strlen(name) + 1);
	}

#ifdef IPM_USE_AVAILABLE_MEMORY
	/* FIXME check if memory size has changed. This can reduce the capacity */
#endif
	/* Assign address post first "created" check */	
	ipm->addr = req.addr + sizeof(struct ipm_manager);
	
	if (req.created) {

		/* Initialize control segment ids */		
		for (i = 0; i < nr_cseg; i++)
			ipm->segs[i].dseg_id = i;
	}
	
	ipm->created = req.created;

	return ipm;
}

static void ipm_data_segment_free(struct ipm_manager *ipm, struct ipm_segment *seg)
{
	munmap(seg->addr, ipm->dseg_size);
}

static void ipm_data_segment_destroy(struct ipm_context *ctx,
			struct ipm_manager *ipm, struct ipm_segment *seg)
{
	char path[PATH_MAX];
	
	/* release memory first */
	ipm_data_segment_free(ipm, seg);
	sprintf(path, "%s-data-%u-%u", ipm->prefix, seg->cseg_id,
						seg->dseg_id);
	/* from from ^disk^ */
	shm_unlink(path);
	ipm_data_segment_clear_loaded(ctx, seg);
}

static void ipm_manager_destroy_master_segment(struct ipm_manager *ipm)
{
	/* TODO Release memory in order */
	//free(ipm->prefix);
	//shm_unlink(ipm->path);
	//free(ipm->path);
	munmap(ipm, ipm->mseg_size);
}

static int ipm_manager_init_control_segment(struct ipm_context *ctx,
					struct ipm_manager *ipm)
{
	struct ipm_control *ctrl = &ipm->control;
	unsigned int i;
	
	if (likely(ipm->cseg_cursor > 0)) {
		/* Open all previously created segments */
		for (i = 0; i < ipm->cseg_cursor; i++)
			__ipm_manager_create_control_segment(ctx, ipm, ipm->segs + i);
	
		/* Last control segment */
		ctrl->segment = ipm->segs + (ipm->cseg_cursor - 1);
	}
		
	/* Simple as that, this is a process local mutex */
	return pthread_mutex_init(&ctrl->lock, NULL);
}

static int ipm_manager_init_segment_list(struct ipm_manager *ipm,
				struct ipm_segments *list,
				unsigned long index)
{
	pthread_mutexattr_t attr;
	int err;
	
	err = pthread_mutexattr_init(&attr);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	err = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
	if (IS_ERR_VALUE(err))
		goto out_fail;
		
	err = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	err = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	err = pthread_mutex_init(&list->lock, &attr);
	if (IS_ERR_VALUE(err))
		goto out_fail;

	list->seg = ipm->segs - index;
	list->seg->segs = list->seg;
	list->list = &list->seg->list;

	if (unlikely(ipm->created))
		IPM_INIT_LIST_HEAD(list->list, IPM_INDEX(-index, 0));
	
	printf("inited segment list [%lu] %p\n", index, list->list);
	
	return 0;
	
out_fail:
	return ERR_FROM_ERRNO();
}

int __ipm_manager_try_shrink(struct ipm_context *ctx, struct ipm_manager *ipm,
				struct ipm_segments *ipms, unsigned int ts)
{
	struct ipm_segment *seg, *next;
	struct ipm_segments *temp;
	unsigned int nr = 0;
	
	ipm_segments_lock(ipms);
	
	if (unlikely(ipm_list_empty(ipms->list)))
		goto done;
		
	temp = &ipm->cleanup;
	
	/* Find segment in writable list older than cutoff. Iterate forward 
	 * first entry will be the oldest since we add items to the end of the 
	 * list.
	 */
	ipm_for_each_lru_safe(ipm, seg, next, ipms->list) {
		/* Likely we keep only recent entries here */
		if (likely(seg->ts > ts))
			break;

		ipm_list_del_init(ipm, &seg->link);
		ipm_list_add_tail(ipm, &seg->link, temp->list);
	}

	ipm_segments_unlock(ipms);

	/* Cleanup is done it two passes to avoid locking available list 
	 * for the duration of all system calls. 
	 */		

	/* Pass 1: loop trough all entries and destroy the data */
	ipm_list_for_each_entry(ipm, seg, temp->list)
		ipm_data_segment_destroy(ctx, ipm, seg);	

	/* Pass 2: loop trough all entries unlink from temp and link to available */
	ipms = &ipm->available;

	ipm_segments_lock(ipms);
	ipm_list_for_each_entry_safe(ipm, seg, next, temp->list) {
		ipm_list_del_init(ipm, &seg->link);
		ipm_list_add_tail(ipm, &seg->link, ipms->list);
		nr++;
	}
done:
	ipm_segments_unlock(ipms);
	
	return nr;
}

int ipm_try_shrink(struct ipm_context *ctx, unsigned int ts)
{
	struct ipm_manager *ipm = ctx->ipm;
	return __ipm_manager_try_shrink(ctx, ipm, &ipm->writable, ts);
}

int ipm_try_shrink_readable(struct ipm_context *ctx, unsigned int ts)
{
	struct ipm_manager *ipm = ctx->ipm;
	return __ipm_manager_try_shrink(ctx, ipm, &ipm->readable, ts);
}

static void *__ipm_manager_shrink(void *arg)
{
	struct ipm_context *ctx = arg;
	struct ipm_manager *ipm = ctx->ipm;
	unsigned int orig_cutoff = ipm->shrink_cutoff;
	long err, stop = 0;
	
	while (!stop) {
		unsigned int nr, ts;
		struct timespec cts;
		
		ts = time(NULL) - ipm->shrink_cutoff;
		nr = ipm_try_shrink(ctx, ts);
		if (likely(nr))
			printf("cleaned up %u segments\n", nr);

		clock_gettime(CLOCK_REALTIME, &cts);
		err = pthread_mutex_lock(&ipm->shrink_lock);
		if (IS_ERR_VALUE(err)) {
			err = ERR_FROM_ERRNO();
			break;
		}
			
		/* Restore original cutoff period if shrink was forced.
		 * Protected by shrink_lock
		 */
		if (unlikely(ipm->shrink_cutoff != orig_cutoff))
			ipm->shrink_cutoff = orig_cutoff;

		cts.tv_sec += ipm->shrink_cutoff;

		err = pthread_cond_timedwait(&ipm->shrink_cond,
				&ipm->shrink_lock, &cts);

		if (IS_ERR_VALUE(err) && errno != ETIMEDOUT) {
			err = ERR_FROM_ERRNO();
			stop = 1;
		}
		
		err = pthread_mutex_unlock(&ipm->shrink_lock);
		if (IS_ERR_VALUE(err)) {
			err = ERR_FROM_ERRNO();
			stop = 1;
		}		
	}
	
	if (IS_ERR_VALUE(err))
		printf("ipm: cleanup thread exiting: %s\n", strerror(-err));
	
	return ERR_CAST_VALUE(err);
}

int ipm_shrink(struct ipm_context *ctx)
{
	struct ipm_manager *ipm = ctx->ipm;
	int err = pthread_mutex_lock(&ipm->shrink_lock);
	if (IS_ERR_VALUE(err)) {
		err = ERR_FROM_ERRNO();
		goto out_fail;
	}
		
	ipm->shrink_cutoff = 0;

	err = pthread_cond_signal(&ipm->shrink_cond);
	if (IS_ERR_VALUE(err))
		err = ERR_FROM_ERRNO();

	pthread_mutex_lock(&ipm->shrink_lock);			

out_fail:
	return err;
}

int ipm_setup_shrink(struct ipm_context *ctx, unsigned int cutoff)
{
	struct ipm_manager *ipm = ctx->ipm;
	/* TODO setup shrink cond and lock */
	ipm->shrink_cutoff = cutoff;
	return pthread_create(&ipm->shrink_thread, NULL, __ipm_manager_shrink, ipm);	
}

struct ipm_init_lock {
	sem_t		sem;
	void 		*addr;
} *lock;

static void *ipm_mananger_prepare(const char *name)
{
	struct ipm_segment_request req;
	char path[PATH_MAX];
	void *addr;
	int err;	

	sprintf(path, "%s-master-lock", name);
	
	req.addr = NULL;
	req.size = PAGE_SIZE;
	req.path = path;

	err = ipm_manager_create_segment(&req);
	if (IS_ERR_VALUE(err))
		return ERR_PTR_FROM_ERRNO();
		
	lock = req.addr;	
	if (req.created) {
		lock->addr = 0;

		printf("leader\n");
		err = sem_init(&lock->sem, 1, 0);
		if (IS_ERR_VALUE(err))
			return ERR_PTR_FROM_ERRNO();

		addr = NULL;
	} else {
		sleep(1);
		printf("follower\n");
		err = sem_wait(&lock->sem);
		if (IS_ERR_VALUE(err))
			return ERR_PTR_FROM_ERRNO();
			
		addr = lock->addr;
		printf("follower got %p\n", addr);
	}

	return addr;
}

static void ipm_mananger_update(struct ipm_manager *ipm, void *addr)
{
	if (addr) {
		/* follower */
		char path[PATH_MAX];

		munmap(lock, PAGE_SIZE);
		printf("follower is ready at %p\n", addr);
		sprintf(path, "%s-master-lock", ipm->prefix);
		shm_unlink(path);
	} else {
		/* leader */
		lock->addr = ipm;	
		printf("leader addr at %p\n", lock->addr);
		sem_post(&lock->sem);
		munmap(lock, PAGE_SIZE);
	}
}

static void __ipm_context_destroy(struct ipm_context *ctx)
{
	free(ctx->map);
	free(ctx);
}

static struct ipm_context *__ipm_context_create(struct ipm_manager *ipm,
						enum ipm_role role)
{
	struct ipm_context *ctx = calloc(1, sizeof(struct ipm_context));
	int err;
		
	if (unlikely(!ctx))
		goto out_fail;
		
	ctx->map = calloc(CSEG_PER_MSEG, sizeof(struct ipm_segment_flags));
	if (unlikely(!ctx->map))
		goto out_free_ctx;

	err = pthread_spin_init(&ctx->lock, 0);
	if (IS_ERR_VALUE(err))
		goto out_free_ctx;

	ctx->role = role;
	ctx->ipm = ipm;
	
	return ctx;	

out_free_ctx:
	free(ctx);
out_fail:
	return ERR_PTR_FROM_ERRNO();
}

struct ipm_context *ipm_context_create(const char *name, unsigned long dseg_size,
						enum ipm_role role)
{
	unsigned long nr_csegs, mseg_size;
#ifdef IPM_USE_AVAILABLE_MEMORY
	unsigned long nr_dsegs, nr_bytes;
#endif
	struct ipm_context *ctx = ERR_PTR(-EINVAL); 
	struct ipm_manager *ipm;
	void *addr;
	int err;

	(void)role;
	
#ifdef IPM_USE_AVAILABLE_MEMORY
	nr_bytes = system_memory_available();
	if (IS_ERR_VALUE(nr_bytes))
		return ERR_CAST_VALUE(nr_bytes);

	dseg_size = ALIGN(dseg_size, PAGE_SIZE);
	/* Total number of allocatable segments */
	nr_dsegs = nr_bytes / dseg_size;

	/* Total number of control segments needed */
	nr_csegs = nr_dsegs / DSEG_PER_CSEG;
#else
	nr_csegs = CSEG_PER_MSEG;
#endif
	mseg_size = sizeof(struct ipm_manager) + (nr_csegs * sizeof(struct ipm_segment));
	mseg_size = ALIGN(mseg_size, PAGE_SIZE);

	addr = ipm_mananger_prepare(name);
	/* Initialize the master segment */
	ipm = ipm_manager_create_master_segment(name, nr_csegs, mseg_size,
							dseg_size, addr);
	if (IS_ERR(ipm))
		goto out_fail;

	ctx = __ipm_context_create(ipm, role);
	if (IS_ERR(ctx)) {
		err = PTR_ERR(ctx);
		goto out_release_ipm;
	}

	err = ipm_manager_init_control_segment(ctx, ipm);
	if (IS_ERR_VALUE(err))
		goto out_release_ctx;


	/* Leader can initialize those only */
	if (!addr) {
		/* Initialize writable list */		
		err = ipm_manager_init_segment_list(ipm, &ipm->writable, 1);
		if (IS_ERR_VALUE(err))
			goto out_release_ctx;
		
		/* Initialize readable list */		
		err = ipm_manager_init_segment_list(ipm, &ipm->readable, 2);
		if (IS_ERR_VALUE(err))
			goto out_release_ctx;

		/* Initialize available list */		
		err = ipm_manager_init_segment_list(ipm, &ipm->available, 3);
		if (IS_ERR_VALUE(err))
			goto out_release_ctx;

		/* Initialize cleanup list */		
		err = ipm_manager_init_segment_list(ipm, &ipm->cleanup, 4);
		if (IS_ERR_VALUE(err))
			goto out_release_ctx;
	}

	/* initialization is done, update other party */
	ipm_mananger_update(ipm, addr);

out_fail:	
	return ctx;

out_release_ctx:
	__ipm_context_destroy(ctx);
out_release_ipm:
	ipm_manager_destroy_master_segment(ipm);
	return ERR_CAST_VALUE(err);
}

static struct ipm_segment *ipm_try_get_segment(struct ipm_manager *ipm,
						struct ipm_segments *ipms)
{
	struct ipm_segment *seg = ERR_PTR(-ENOENT);
	
	ipm_segments_lock(ipms);
	/* No free segments , create new control segment */
	if (unlikely(ipm_list_empty(ipms->list))) {
		ipm_segments_unlock(ipms);	
		goto out_fail;
	}

	/* We have a free element take the last used one */
	seg = ipm_last_segment(ipm, ipms->list);
	ipm_list_del_init(ipm, &seg->link);
	ipm_segments_unlock(ipms);	

out_fail:
	return seg;
}

unsigned int ipm_get_segment_id(struct ipm_segment *seg)
{
	return seg->index;
}

void *ipm_get_segment_data(struct ipm_segment *seg)
{
	return seg->addr;
}

struct ipm_segment *ipm_get_writable_segment(struct ipm_context *ctx)
{
	struct ipm_manager *ipm = ctx->ipm;
	struct ipm_segment *seg;

	/* Writable list contains most recent entries, try it first */
	seg = ipm_try_get_segment(ipm, &ipm->writable);
	if (!IS_ERR(seg))
		goto done;
	
	/* Bummer, try recently freed segments by ipm_manager_shrink() */
	seg = ipm_try_get_segment(ipm, &ipm->available);
	if (!IS_ERR(seg))
		goto done;
		
	/* Worst case from control segment */
	seg = __ipm_manager_alloc_data_segment(ctx, ipm);

done:			
	if (!IS_ERR(seg)) {
		int err = __ipm_manager_create_data_segment(ctx, ipm, seg);	
		if (IS_ERR_VALUE(err))
			seg = ERR_CAST_VALUE(err);
	}	

	return seg;
}

void ipm_make_readable_segment(struct ipm_context *ctx, struct ipm_segment *seg)
{
	struct ipm_manager *ipm = ctx->ipm;
	struct ipm_segments *ipms = &ipm->readable;
	
	/* Put segment to the back of readable list */
	ipm_segments_lock(ipms);
	seg->flags |= IPM_SEG_READABLE;

	ipm_list_add_tail(ipm, &seg->link, ipms->list);
	ipm_segments_unlock(ipms);
}

struct ipm_segment *ipm_get_readable_segment(struct ipm_context *ctx)
{
	struct ipm_manager *ipm = ctx->ipm;
	struct ipm_segment *seg;
	
	seg = ipm_try_get_segment(ipm, &ipm->readable);
	if (!IS_ERR(seg)) {
		int err = __ipm_manager_create_data_segment(ctx, ipm, seg);	
		if (IS_ERR_VALUE(err))
			seg = ERR_CAST_VALUE(err);
	}	

	return seg;
}

struct ipm_segment *ipm_get_segment_by_id(struct ipm_context *ctx, unsigned int id)
{
	struct ipm_manager *ipm = ctx->ipm;
	struct ipm_segment *seg = ipm_data_entry(ipm, id);
	int err;
	
	if (unlikely(!(seg->flags & IPM_SEG_READABLE))) {
		seg = ERR_PTR(-EINVAL);
	} else {
		struct ipm_segments *ipms = &ipm->readable;

		ipm_segments_lock(ipms);
		ipm_list_del_init(ipm, &seg->link);		
		ipm_segments_unlock(ipms);

		err = __ipm_manager_create_data_segment(ctx, ipm, seg);	
		if (IS_ERR_VALUE(err))
			seg = ERR_CAST_VALUE(err);
	}
	
	return seg;
}

void ipm_release_readable_segment(struct ipm_context *ctx, struct ipm_segment *seg)
{
	struct ipm_manager *ipm = ctx->ipm;
	struct ipm_segments *ipms = &ipm->writable;

	seg->ts = time(NULL);
	/* Push the segment to the end of the list. It will be the first one 
	 * allocated from ipm_get_writable_segment()
	 */
	ipm_segments_lock(ipms);
	seg->flags &= ~IPM_SEG_READABLE;
	ipm_list_add_tail(ipm, &seg->link, ipms->list);
	ipm_segments_unlock(ipms);
}

