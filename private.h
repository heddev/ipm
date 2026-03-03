
#ifndef __IPM_PRIVATE_H__
#define __IPM_PRIVATE_H__

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <error.h>
#include <linux/limits.h>
#include <semaphore.h>
#include "ipm.h"

#define new not_keyword

/* Number of data segments per control segment */
#define CSEG_PER_MSEG	(1U << 14)
#define DSEG_PER_CSEG	(1U << 16)
#define PAGE_SIZE 	(1U << 12)

#ifndef __cache_aligned
/* Not the smartest way but on x86_64 , a cache line is 64B */
#define __cache_aligned __attribute__((aligned(64)))
#endif

#ifndef container_of
#define container_of(ptr, type, member) ({			\
	const typeof( ((type *)0)->member ) *__mptr = (ptr);	\
	(type *)( (char *)__mptr - offsetof(type,member) );})
#endif

#undef offsetof
#ifdef __compiler_offsetof
#define offsetof(type, member) __compiler_offsetof(type, member)
#else
#define offsetof(type, member) ((size_t)&((type *)0)->member)
#endif 

#ifndef likely
#define likely(x)	__builtin_expect(!!(x), 1)
#endif

#ifndef unlikely
#define unlikely(x)	__builtin_expect(!!(x), 0)
#endif

#define MAX_ERRNO	4095

#define __ALIGN(val, align)	(((val) + (align)) & ~(align))
#define ALIGN(val, align)	__ALIGN((val), ((align) - 1))

#define IS_ERR_VALUE(x)	\
	unlikely(((unsigned long)x) >= (unsigned long)-MAX_ERRNO)

#define IPM_DSEG_INDEX_BITS	16
#define IPM_DSEG_INDEX_MASK	((1UL << (IPM_DSEG_INDEX_BITS)) - 1)
/* Casting to short is important to get index -1 and -2 for free and busy lists */
#define IPM_INDEX_TO_CSEG(v)	((short)((v) >> IPM_DSEG_INDEX_BITS))
#define IPM_INDEX_TO_DSEG(v)	((unsigned short)(((v) & IPM_DSEG_INDEX_MASK)))
#define IPM_INDEX(ci, do)	(((ci) << IPM_DSEG_INDEX_BITS) | (do))
#define IPM_LIST_POISON		(-1U)

enum {
	IPM_SEG_LOADED		= 1,
	IPM_SEG_READABLE	= 2
};

struct ipm_list_head {
	unsigned int 	prev;
	unsigned int 	next;
	unsigned int	index;
};

struct ipm_segment {
	/* link to free/busy list */
	union {
		struct ipm_list_head	 link;
		struct ipm_list_head	 list;
	};
	
	/* timestamp of last used, seconds granularity */
	unsigned int 			ts;
	/* cursor, used for control segments */
	unsigned int 			cursor;
	union {
		/* mmap address */
		void 			*addr;	
		/* convenient cast for control segments */
		struct ipm_segment	*segs;
	};

	/* segment id used in linked list */
	union {
		struct {
			unsigned short	dseg_id;
			short 		cseg_id;	
		};

		unsigned int 		index;
	};

	unsigned int 			flags;

} __cache_aligned;

struct ipm_segments {
	/* Process shared nutex */
	pthread_mutex_t 		lock;
	/* list of segments */
	struct ipm_list_head 		*list;	
	struct ipm_segment  		*seg;
} __cache_aligned;

struct ipm_control {
	pthread_mutex_t 		lock;
	/* Segment from which we are allocating segment structures.
	 * This list will never shrink.
	 */
	struct ipm_segment 		*segment;
} __cache_aligned;

struct ipm_segment_request {
	unsigned long 			size;
	void 				*addr;
	char				*path;
	int 				created;
};

/*
 * Structure alignment and compiller padding is very important for keeping 
 * proper segment offsets. Non-pointer doubly linked lists are tricky. 
 * Do not edit this structure unless you are familiar with those !
 */
struct ipm_manager {
	/* list of writable segment */
	struct ipm_segments 		writable;
	/* list of readable segments */
	struct ipm_segments		readable;
	/* list of available (freed) segments */
	struct ipm_segments		available;
	/* list used for cleanup */
	struct ipm_segments		cleanup;
	/* mmap address */
	void 				*addr;	
	/* Current control segment , we use it to allocate data segment 
	 * structures when needed. Once the segment is exhausted , a new one 
	 * control segment is created
	 */
	struct ipm_control		control;
	unsigned int 			cseg_cursor;
	unsigned int 			cseg_max;	
	unsigned long 			dseg_id;
	unsigned long 			dseg_size;
	unsigned long 			cseg_size;
	unsigned long 			mseg_size;
	unsigned long 			created;

	pthread_cond_t			shrink_cond;
	pthread_mutex_t			shrink_lock;
	pthread_t			shrink_thread;
	unsigned long			shrink_cutoff;
	
	char 				prefix[32];
	/* __segs is not accessed directly, but through segs[-index]
	 * It holds dummy segments for writable, readable, 
	 * available and cleanup lists
	 */
	unsigned char 			__segs[sizeof(struct ipm_segment) * 4];
	struct ipm_segment		segs[0];
};

struct ipm_segment_flags {
	/* Data segment bitmap */
	unsigned long 			*map;
	unsigned int 			flags;
};

struct ipm_context
{
	pthread_spinlock_t		lock;
	struct ipm_manager 		*ipm;
	/* Control segment load map */
	struct ipm_segment_flags	*map;
	/* Number of control segments mapped so far */
	unsigned long 			map_size;
	enum ipm_role			role;
};

static inline int IS_ERR(const void *ptr)
{
	return IS_ERR_VALUE((unsigned long)ptr);
}

static inline void *ERR_CAST(const void *ptr)
{
	/* cast away the const */
	return (void *)ptr;
}

static inline void *ERR_CAST_VALUE(const long val)
{
	return (void *)val;
}

static inline void *ERR_PTR(long error)
{
	return (void *)error;
}

static inline void *ERR_PTR_FROM_ERRNO(void)
{
	return ERR_CAST_VALUE(-errno);
}

static inline long ERR_FROM_ERRNO(void)
{
	return (-errno);
}

static inline long PTR_ERR(const void *ptr)
{
	return (long)ptr;
}

/* Segment list based on linux linked list (<linux/list.h>) */
static inline struct ipm_segment *ipm_data_entry(struct ipm_manager *ipm,
						unsigned int index)
{
	struct ipm_segment *seg = ipm->segs + IPM_INDEX_TO_CSEG(index);
	return seg->segs + IPM_INDEX_TO_DSEG(index);
}

static inline struct ipm_list_head *ipm_data_head(struct ipm_manager *ipm,
						unsigned int index)
{
	return ((void *)(ipm_data_entry(ipm, index))) +
		offsetof(struct ipm_segment, link);
}

static inline void __ipm_list_head_print(struct ipm_manager *ipm,
				struct ipm_list_head *head, const char *func,
								int line)
{
	printf("head %p [%d:%u] { prev [%d:%u], next [%d:%u] } %s@%d \n",
		container_of(head, struct ipm_segment, link),
		IPM_INDEX_TO_CSEG(head->index),
		IPM_INDEX_TO_DSEG(head->index),
		IPM_INDEX_TO_CSEG(head->prev),
		IPM_INDEX_TO_DSEG(head->prev),
		IPM_INDEX_TO_CSEG(head->next),
		IPM_INDEX_TO_DSEG(head->next),
		func, line
	);		
}

#define ipm_list_head_print(ipm, head) 	\
	__ipm_list_head_print(ipm, head, __func__, __LINE__);
	
static inline void IPM_INIT_LIST_HEAD(struct ipm_list_head *list,
					unsigned int index)
{
	list->next = index;
	list->prev = index;
	list->index = index;
}

static inline void __ipm_list_add(struct ipm_list_head *new,
			      struct ipm_list_head *prev,
			      struct ipm_list_head *next)
{
	next->prev = new->index;
	new->next = next->index;
	new->prev = prev->index;
	prev->next = new->index;
}

static inline void ipm_list_add(struct ipm_manager *ipm, struct ipm_list_head *new,
						struct ipm_list_head *head)
{
	__ipm_list_add(new, head, ipm_data_head(ipm, head->next));
}

static inline void ipm_list_add_tail(struct ipm_manager *ipm,
			struct ipm_list_head *new, struct ipm_list_head *head)
{
	__ipm_list_add(new, ipm_data_head(ipm, head->prev), head);
}

static inline void __ipm_list_del(struct ipm_manager *ipm, 
			struct ipm_list_head *prev, struct ipm_list_head *next)
{
	next->prev = prev->index;
	prev->next = next->index;
}

static inline void __ipm_list_del_entry(struct ipm_manager *ipm, 
				struct ipm_list_head *entry)
{
	__ipm_list_del(ipm, ipm_data_head(ipm, entry->prev),
		ipm_data_head(ipm, entry->next));
}

static inline void ipm_list_del(struct ipm_manager *ipm,
				struct ipm_list_head *entry)
{
	__ipm_list_del(ipm, ipm_data_head(ipm, entry->prev),
		ipm_data_head(ipm, entry->next));

	entry->next = IPM_LIST_POISON;
	entry->prev = IPM_LIST_POISON;
}

static inline void ipm_list_del_init(struct ipm_manager *ipm,
					struct ipm_list_head *entry)
{
	__ipm_list_del_entry(ipm, entry);
	IPM_INIT_LIST_HEAD(entry, entry->index);
}

static inline int ipm_list_empty(const struct ipm_list_head *head)
{
	return head->next == head->index;
}

#define ipm_last_segment(ipm, head)					\
	ipm_data_entry(ipm, (head)->prev)

#define ipm_first_segment(ipm, head) 					\
	ipm_data_entry(ipm, (head)->next)

#define ipm_next_segment(ipm, pos) 					\
	ipm_data_entry(ipm, (pos)->link.next)

#define ipm_prev_segment(ipm, pos) 					\
	ipm_data_entry(ipm, (pos)->link.prev)

#define ipm_list_for_each_entry(ipm, pos, head)				\
	for (pos = ipm_first_segment(ipm, head);				\
	     pos->link.index != (head)->index;				\
	     pos = ipm_next_segment(ipm, pos))

#define ipm_list_for_each_entry_safe(ipm, pos, n, head)			\
	for (pos = ipm_first_segment(ipm, head),				\
		n = ipm_next_segment(ipm, pos);				\
	     pos->link.index != (head)->index; 				\
	     pos = n, n = ipm_next_segment(ipm, n))

#define ipm_list_for_each_entry_reverse(ipm, pos, head)			\
	for (pos = ipm_last_segment(ipm, head);				\
	     pos->link.index != (head)->index; 				\
	     pos = ipm_prev_segment(ipm, pos))

#define ipm_list_for_each_entry_safe_reverse(ipm, pos, n, head)		\
	for (pos = ipm_last_segment(ipm, head),				\
		n = ipm_prev_segment(pos, member);			\
	     pos->link.index != (head)->index; 				\
	     pos = n, n = ipm_prev_segment(n, member))
	     
#define ipm_for_each_lru(ipm, entry, list)				\
	ipm_list_for_each_entry(ipm, entry, list)

#define ipm_for_each_lru_safe(ipm, entry, next, list)			\
	ipm_list_for_each_entry_safe(ipm, entry, next, list)

#define ipm_for_each_mru(ipm, entry, list)				\
	ipm_list_for_each_entry_reverse(ipm, entry, list)

#define ipm_for_each_mru_safe(ipm, entry, next, list)			\
	ipm_list_for_each_entry_safe_reverse(ipm, entry, next, list)

#endif /* !__IPM_PRIVATE_H__ */

