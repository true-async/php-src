	/* (c) 2007,2008 Andrei Nigmatulin */

#ifndef FPM_REQUEST_H
#define FPM_REQUEST_H 1

#include <time.h>
#ifdef HAVE_TIMES
# include <sys/times.h>
#endif

/* hanging in accept() */
void fpm_request_accepting(void);
/* start reading fastcgi request from very first byte */
void fpm_request_reading_headers(void);
/* not a stage really but a point in the php code, where all request params have become known to sapi */
void fpm_request_info(void);
/* the script is executing */
void fpm_request_executing(void);
/* request ended: script response have been sent to web server */
void fpm_request_end(void);
/* request processed: cleaning current request */
void fpm_request_finished(void);

struct fpm_child_s;
struct timeval;

/* A child serving requests side by side took one more while busy: it is counted
 * as fpm_request_reading_headers() counts the first. */
void fpm_request_accepted_beside(void);

/* What the scoreboard shows of a request, kept aside while a child serving
 * requests side by side shows another one. */
struct fpm_request_shown {
	struct timeval accepted;
	time_t accepted_epoch;
#ifdef HAVE_TIMES
	struct tms cpu_accepted;
#endif
	char request_uri[512];
	char query_string[2048];
	char request_method[16];
	size_t content_length;
	char script_filename[512];
	char auth_user[32];
};

/* The request is taken now; nothing is known of it yet. */
void fpm_request_shown_begin(struct fpm_request_shown *shown);
/* What fpm_request_info() shows, from the request's own state. */
void fpm_request_shown_fill(struct fpm_request_shown *shown);
/* Shows a request kept aside as the one executing: request_terminate_timeout, the
 * slow log and the request's duration run from its accepted. */
void fpm_request_show(const struct fpm_request_shown *shown);

/* Seconds past request_terminate_timeout after which the master stops a child
 * serving requests side by side: the child cancels the request at the limit. */
#define FPM_WORKER_TERMINATE_GRACE 2

void fpm_request_check_timed_out(struct fpm_child_s *child, struct timeval *tv, int terminate_timeout, int slowlog_timeout, int track_finished);
int fpm_request_is_idle(struct fpm_child_s *child);
const char *fpm_request_get_stage_name(int stage);
int fpm_request_last_activity(struct fpm_child_s *child, struct timeval *tv);

enum fpm_request_stage_e {
	FPM_REQUEST_CREATING,
	FPM_REQUEST_ACCEPTING,
	FPM_REQUEST_READING_HEADERS,
	FPM_REQUEST_INFO,
	FPM_REQUEST_EXECUTING,
	FPM_REQUEST_END,
	FPM_REQUEST_FINISHED
};

#endif
