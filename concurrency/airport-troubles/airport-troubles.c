#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>

#define NUM_SCANNERS   3
#define NUM_HANDLERS   2
#define BELT_CAPACITY  2
#define T_DEFAULT      1    
#define T_SCAN         2
#define MAXS           100000

struct arrival {
    long time;
    int id;
    int type;
    int order;
    int ticket;
};

// order-stable output
struct line { 
    long time, order, seq; 
    char text[160]; 
};
static struct line *outbuf = NULL;
static int  outcount = 0;
static int out_cap = 0;
static long out_seq  = 0;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t go_cv = PTHREAD_COND_INITIALIZER;  // scheduler -> workers
static pthread_cond_t park_cv = PTHREAD_COND_INITIALIZER;  // workers -> schedulers

static long now = 0;  // current time
static long epoch = 0; // increments every tick, workers wake when it grows
static int live = 0;
static int parked = 0;
static unsigned long state_version = 0; // changed on every shared-state change
static int  ready = 0;     // workers that have registered at startup  
static pthread_cond_t ready_cv = PTHREAD_COND_INITIALIZER; 
static int  num_workers = 0;
static int stuck = 0;
static int shutdown_requested = 0;

// Next input event in chronological (time, original-order) order.
static int next_ticket = 0;

// worker states
#define ST_RUN 0
#define ST_TIME 1  // blocked untill wait time
#define ST_COND 2   // blocked on a condition variable
#define ST_DONE 3   // finished

struct ctl {
    int state;
    long want_time;  // useful only when state == ST_TIME
    long my_epoch;
};
static struct ctl ctl[MAXS + 10];
static __thread int me = -1;

// worker helper fucntions

// waits for the scheduler to start new tick i.e. block until our epoch is behind the global epoch.
static int await_tick(void) {
    while (ctl[me].my_epoch == epoch && ctl[me].state != ST_DONE && !shutdown_requested)
        pthread_cond_wait(&go_cv, &lock);
    if (shutdown_requested) return 0;
    ctl[me].my_epoch = epoch;
    return 1;
}

static void park(int state, long time) {
    ctl[me].state = state;
    ctl[me].want_time = time;
    parked++;
    pthread_cond_signal(&park_cv);
}

static int busy_until(long t) {
    while (now < t) {
        park(ST_TIME, t);
        if (!await_tick()) return 0;
    }
    return 1;
}

#define GUARD(expr) do { while(!(expr)) { park(ST_COND, 0); if (!await_tick()) return 0; } } while(0)

static void made_progress(void) { state_version++; }

static void finish(void) {
    ctl[me].state = ST_DONE;
    live--;
    state_version++;
    parked++;                 
    pthread_cond_signal(&park_cv);
}

// shared airport state
static int scanners_free = NUM_SCANNERS;

static int officer_in_hall = 0;
static int students_in_hall = 0;
static int unscanned_in_hall = 0;

static int stamped[MAXS];
static long stamp_time[MAXS];
static int bag_loaded[MAXS];
static int student_order[MAXS];

static int in_halls[MAXS];
static int hall_n = 0;
static int students_leaving = 0;
static void hall_remove(int id) {
    for (int k = 0; k < hall_n; k++)
        if (in_halls[k] == id) { in_halls[k] = in_halls[--hall_n]; return; }
}

static int belt_used = 0;
static int ready_q[MAXS];
static int rq_head = 0, rq_tail = 0;

static int total_students = 0;
static int claimed_count = 0; 

static void emit(long time, long order, const char *fmt, ...) {
    va_list ap;
    if (outcount == out_cap) {
        int newcap = out_cap ? out_cap * 2 : 1024;
        struct line *newbuf = realloc(outbuf, (size_t)newcap * sizeof *newbuf);
        if (!newbuf) {
            fprintf(stderr, "airport: out of memory\n");
            exit(EXIT_FAILURE);
        }
        outbuf = newbuf;
        out_cap = newcap;
    }
    struct line *l = &outbuf[outcount++];
    l->time = time; l->order = order; l->seq = out_seq++;
    va_start(ap, fmt);
    vsnprintf(l->text, sizeof l->text, fmt, ap);
    va_end(ap);
}
static int cmp_line(const void *a, const void *b) {
    const struct line *x = a, *y = b;
    if (x->time  != y->time)  return x->time < y->time ? -1 : 1;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    if (x->seq < y->seq) return -1;
    if (x->seq > y->seq) return 1;
    return 0;
}
static int cmp_arrival(const void *a, const void *b) {
    const struct arrival *x = a, *y = b;
    if (x->time != y->time) return x->time < y->time ? -1 : 1;
    if (x->order != y->order) return x->order < y->order ? -1 : 1;
    return 0;
}
static void flush_output(void) {
    qsort(outbuf, outcount, sizeof(struct line), cmp_line);
    for (int i = 0; i < outcount; i++) puts(outbuf[i].text);
}

static int students_run(struct arrival *a) {
    int id = a->id, ord = a->order;
    student_order[id] = ord;

    // arrival time
    busy_until(a->time);

    GUARD(a->ticket == next_ticket);
    GUARD(!officer_in_hall);
    emit(now, ord, "%ld Student %d enters", now, id);
    students_in_hall++;
    unscanned_in_hall++;
    in_halls[hall_n++] = id;
    next_ticket++;
    made_progress();
    if (!busy_until(now + T_DEFAULT)) return 0;  // entering takes 1 unit time

    GUARD(scanners_free > 0);
    scanners_free--;
    made_progress();
    emit(now, ord, "%ld Student %d scans passport", now, id);
    if (!busy_until(now + T_SCAN)) return 0;
    scanners_free++;
    unscanned_in_hall--;
    made_progress();

    // wait to be approved (the officer sets stamped[] + stamp_time[]) 
    GUARD(stamped[id]);
    if (!busy_until(stamp_time[id])) return 0;
    emit(now, ord, "%ld Student %d receives stamp", now, id);
    if (!busy_until(now + T_DEFAULT)) return 0;

    // bag becomes loadable
    ready_q[rq_tail++] = id;
    made_progress();

    // leaves the hall
    GUARD(!officer_in_hall);
    students_leaving++;
    emit(now, ord, "%ld Student %d leaves hall", now, id);
    made_progress();
    if (!busy_until(now + T_DEFAULT)) return 0;
    hall_remove(id);
    students_in_hall--;
    students_leaving--;
    made_progress();

    GUARD(bag_loaded[id]);
    emit(now, ord, "%ld Student %d collects bag", now, id);
    if (!busy_until(now + T_DEFAULT)) return 0;
    belt_used--;
    made_progress();

    finish();
    return 1;
}

static int officer_run(struct arrival *visits, int nvisits) {
    for (int v = 0; v < nvisits; v++) {
        int ord = visits[v].order, oid = visits[v].id;

        if (!busy_until(visits[v].time)) return 0;

        GUARD(visits[v].ticket == next_ticket);
        GUARD(students_leaving == 0);
        officer_in_hall = 1;
        emit(now, ord, "%ld Immigration officer %d enters", now, oid);
        next_ticket++;
        made_progress();
        if (!busy_until(now + T_DEFAULT)) return 0;

        GUARD(unscanned_in_hall == 0);

        emit(now, ord, "%ld Immigration officer %d approves", now, oid);
        long st = now + T_DEFAULT;           
        for (int k = 0; k < hall_n; k++) {
            int sid = in_halls[k];
            if (!stamped[sid]) { stamped[sid] = 1; stamp_time[sid] = st; }
        }
        made_progress();

        if (!busy_until(now + T_DEFAULT)) return 0;
        emit(now, ord, "%ld Immigration officer %d leaves", now, oid);
        if (!busy_until(now + T_DEFAULT)) return 0;
        officer_in_hall = 0;
        made_progress();     
    }
    finish();
    return 1;
}

static int handler_run(int hid) {
    for (;;) {
        GUARD(rq_head < rq_tail || claimed_count >= total_students);
        if (claimed_count >= total_students && rq_head >= rq_tail) break;

        int sid = ready_q[rq_head++];
        claimed_count++;
        made_progress();

        GUARD(belt_used < BELT_CAPACITY);
        belt_used++;
        made_progress();
        emit(now, student_order[sid], "%ld Baggage handler %d loads bag for Student %d", now, hid, sid);
        if (!busy_until(now + T_DEFAULT)) return 0;
        bag_loaded[sid] = 1;
        made_progress();
    }
    finish();
    return 1;
}

struct launch { int kind; struct arrival *arr; int nvisits; int hid; int ctl_idx; };
// kind: 0 -> tudent 1 -> officer 2 -> handler 

static void *worker_main(void *p) {
    struct launch *l = p;
    pthread_mutex_lock(&lock);
    me = l->ctl_idx;
    ctl[me].my_epoch = epoch;   // sync to current epoch before first tick 
    ready++;
    pthread_cond_signal(&ready_cv);
    if (!await_tick()) {        // wait for the scheduler's first "go"
        pthread_mutex_unlock(&lock);
        return NULL;
    }
    
    int completed;
    switch (l->kind) {
        case 0: completed = students_run(l->arr); break;
        case 1: completed = officer_run(l->arr, l->nvisits); break;
        case 2: completed = handler_run(l->hid); break;
        default: completed = 0; break;
    }
    if (!completed) finish();
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void *scheduler_main(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lock);

    while (ready < num_workers) 
        pthread_cond_wait(&ready_cv, &lock);

    for (;;) {
        unsigned long ver_before = state_version;
        int round_expected = live;
        parked = 0;
        epoch++;
        pthread_cond_broadcast(&go_cv);

        while (parked < round_expected)
            pthread_cond_wait(&park_cv, &lock);

        if (live == 0) break;
        if (state_version != ver_before)
            continue;    // something changed repoll

        // The tick was completely quiet: no worker could act at `now`.
        long next = -1;
        for (int i = 0; i < num_workers; i++) {
            if (ctl[i].state == ST_TIME && ctl[i].want_time > now)
                if (next == -1 || ctl[i].want_time < next) next = ctl[i].want_time;
        }
        if (next == -1) {
            if (live > 0) {
                fprintf(stderr, "deadlock: %d worker(s) still active, no future event\n", live);
                stuck = 1;
                shutdown_requested = 1;
                pthread_cond_broadcast(&go_cv);
            }
            break;
        }       
        now = next;
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

int main(void) {
    int n;
    if (scanf("%d", &n) != 1) return 0;
    if (n < 0) {
        fprintf(stderr, "airport: invalid input count\n");
        return EXIT_FAILURE;
    }

    struct arrival *arr = calloc(n > 0 ? n : 1, sizeof *arr);
    if (!arr) {
        fprintf(stderr, "airport: out of memory\n");
        return EXIT_FAILURE;
    }
    int *seen_student = calloc(MAXS, sizeof *seen_student);
    if (!seen_student) {
        free(arr);
        fprintf(stderr, "airport: out of memory\n");
        return EXIT_FAILURE;
    }

    int cnt = 0;
    int valid = 1;
    for (int i = 0; i < n; i++) {
        long t; char actor[64]; int id;
        if (scanf("%ld", &t) != 1 || t < 0) { valid = 0; break; }
        if (scanf("%63s", actor) != 1) { valid = 0; break; }
        if (strcmp(actor, "Immigration") == 0) {
            char officer[64];
            if (scanf("%63s", officer) != 1 || strcmp(officer, "officer") != 0) {
                valid = 0;
                break;
            }
            arr[cnt].type = 1;
        } else if (strcmp(actor, "Student") == 0) {
            arr[cnt].type = 0;
        } else {
            valid = 0;
            break;
        }
        if (scanf("%d", &id) != 1 || id < 1 || id >= MAXS) {
            valid = 0;
            break;
        }
        if (arr[cnt].type == 0) {
            if (seen_student[id]) {
                valid = 0;
                break;
            }
            seen_student[id] = 1;
        }
        arr[cnt].time = t;
        arr[cnt].id = id;
        arr[cnt].order = i;
        cnt++;
    }

    free(seen_student);
    if (!valid) {
        free(arr);
        fprintf(stderr, "airport: invalid input\n");
        return EXIT_FAILURE;
    }

    n = cnt;
    qsort(arr, n, sizeof *arr, cmp_arrival);
    for (int i = 0; i < n; i++) arr[i].ticket = i;

    int nstudents = 0, nvisits = 0;
    for (int i = 0; i < n; i++) {
        if (arr[i].type == 0) nstudents++;
        else nvisits++;
    }
    total_students = nstudents;
    num_workers = nstudents + (nvisits > 0 ? 1 : 0) + NUM_HANDLERS;
    if (num_workers > MAXS + 10) {
        free(arr);
        fprintf(stderr, "airport: too many workers\n");
        return EXIT_FAILURE;
    }
    live = num_workers;

    struct arrival *visits = calloc(nvisits > 0 ? nvisits : 1, sizeof *visits);
    if (!visits) {
        free(arr);
        fprintf(stderr, "airport: out of memory\n");
        return EXIT_FAILURE;
    }
    for (int i = 0, k = 0; i < n; i++)
        if (arr[i].type == 1) visits[k++] = arr[i];
    
    int nslots = num_workers > 0 ? num_workers : 1;
    pthread_t *threads = calloc(nslots, sizeof *threads);
    struct launch *launches = calloc(nslots, sizeof *launches);
    if (!threads || !launches) {
        free(threads);
        free(launches);
        free(visits);
        free(arr);
        fprintf(stderr, "airport: out of memory\n");
        return EXIT_FAILURE;
    }

    int nc = 0;
    for (int i = 0; i < n; i++) {
        if (arr[i].type != 0) continue;
        student_order[arr[i].id] = arr[i].order;
        launches[nc] = (struct launch){ 0, &arr[i], 0, 0, nc };
        nc++;
    }
    if (nvisits > 0) {
        launches[nc] = (struct launch){ 1, visits, nvisits, 0, nc };
        nc++;
    }
    for (int h = 0; h < NUM_HANDLERS; h++) {
        launches[nc] = (struct launch){ 2, NULL, 0, h + 1, nc };
        nc++;
    }

    int made = 0;
    while (made < nc) {
        int rc = pthread_create(&threads[made], NULL, worker_main, &launches[made]);
        if (rc != 0) {
            fprintf(stderr, "pthread_create failed: %s\n", strerror(rc));
            pthread_mutex_lock(&lock);
            shutdown_requested = 1;
            pthread_cond_broadcast(&go_cv);
            pthread_mutex_unlock(&lock);

            for (int i = 0; i < made; i++)
                pthread_join(threads[i], NULL);
            pthread_cond_destroy(&go_cv);
            pthread_cond_destroy(&park_cv);
            pthread_cond_destroy(&ready_cv);
            pthread_mutex_destroy(&lock);
            free(outbuf);
            free(threads);
            free(launches);
            free(visits);
            free(arr);

            return EXIT_FAILURE;
        }
        made++;
    }
    num_workers = made;
    live = made;

    scheduler_main(NULL);

    for (int i = 0; i < made; i++) pthread_join(threads[i], NULL);

    flush_output();
    pthread_cond_destroy(&go_cv);
    pthread_cond_destroy(&park_cv);
    pthread_cond_destroy(&ready_cv);
    pthread_mutex_destroy(&lock);
    free(outbuf);
    free(threads);
    free(launches);
    free(visits);
    free(arr);
    return stuck ? EXIT_FAILURE : EXIT_SUCCESS;
}