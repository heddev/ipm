
#ifndef __IPM_H__
#define __IPM_H__

#ifdef __cplusplus
extern "C" {
#endif

/* Forward decl */
typedef struct ipm_segment ipm_segment_t;
typedef struct ipm_context ipm_context_t;

typedef enum ipm_role {
	IPM_ROLE_PRODUCER  = 0,
	IPM_ROLE_CONSUMER
} ipm_role_t;

/* Interprocess memory manager (IPM) routines */

ipm_context_t *ipm_context_create(const char *name, unsigned long seg_size,
							ipm_role_t role);
void ipm_context_destroy(ipm_context_t *ctx);

/* Producer */

/* get most recently used segment (hotest) */
ipm_segment_t *ipm_get_writable_segment(ipm_context_t *ctx);
/* mark the segment ready for processing */
void ipm_make_readable_segment(ipm_context_t *ctx, ipm_segment_t *seg);
/* Launch a thread for periodic segment shrinking */
int ipm_setup_shrink(ipm_context_t *ctx, unsigned int cutoff);
/* Wake up the shrink thead once with cutoff 0 */
int ipm_shrink(ipm_context_t *ctx);
/* Try to shrink segments manually, use this if shrink is not setup up */
int ipm_try_shrink(ipm_context_t *ctx, unsigned int ts);
/* Try shrink readable segments, this will cause data loss. Last resort to free
 * resources. Use in case consumer is dead (or other)
 */
int ipm_try_shrink_readable(ipm_context_t *ctx, unsigned int ts);

/* Consumer */

ipm_segment_t *ipm_get_segment_by_id(ipm_context_t *ctx, unsigned int id);
/* get oldest readable segment */
ipm_segment_t *ipm_get_readable_segment(ipm_context_t *ctx);
/* mark segment as processed and available to producer */
void ipm_release_readable_segment(ipm_context_t *ctx, ipm_segment_t *seg);

/* Misc */

/* get pointer to segment data */
void *ipm_get_segment_data(ipm_segment_t *seg);
unsigned int ipm_get_segment_id(ipm_segment_t *seg);

#ifdef __cplusplus
}
#endif

#endif /* !__IPM_H__ */


