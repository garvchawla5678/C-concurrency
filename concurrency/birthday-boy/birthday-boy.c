#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define inf (INT_MAX / 4)

struct edge {
    int source;
    int destination;
};

struct shared_state {
    int vertex_count;
    int thread_count;
    int edge_count;
    struct edge *edges; 

    int *distance;
    int *next_distance;
    int *private_dist;
    int stop;
    int start;
    int ready_count;
    int aborted;
    pthread_mutex_t start_lock;
    pthread_cond_t start_cv;

    pthread_mutex_t barrier_lock;
    pthread_cond_t barrier_cv;
    int barrier_waiting;  /* threads currently arrived in this phase */
    int barrier_sense;    /* flips each time the barrier releases      */
};

struct worker_arg {
    struct shared_state *shared;
    int id;
};



static void free_shared(struct shared_state *shared) {
    if (!shared) return;
    free(shared->edges);
    free(shared->distance);
    free(shared->next_distance);
    free(shared->private_dist);
}

static int allocate_arrays(struct shared_state *shared) {
    size_t candidates;
    shared->distance = calloc((size_t)shared->vertex_count, sizeof *shared->distance);
    shared->next_distance = calloc((size_t)shared->vertex_count, sizeof *shared->distance);
    if (!shared->distance || !shared->next_distance) return 0;

    if ((size_t)shared->thread_count > SIZE_MAX / (size_t)shared->vertex_count) return 0;
    candidates = (size_t)shared->vertex_count * (size_t)shared->thread_count;
    shared->private_dist = malloc(candidates * sizeof *shared->private_dist);
    if (!shared->private_dist) return 0;

    return 1;
}

static void initialise_distances(struct shared_state *shared, int source) {
    for (int vertex = 0; vertex < shared->vertex_count; vertex++)
        shared->distance[vertex] = inf;
    shared->distance[source] = 0;
}

static void wait_for_start(struct shared_state *shared) {
    pthread_mutex_lock(&shared->start_lock);
    shared->ready_count++;
    pthread_cond_broadcast(&shared->start_cv);
    while (!shared->start)
        pthread_cond_wait(&shared->start_cv, &shared->start_lock);
    pthread_mutex_unlock(&shared->start_lock);
}

static void rendezvous(struct shared_state *shared) {
    pthread_mutex_lock(&shared->barrier_lock);

    int local_sense = shared->barrier_sense;
    shared->barrier_waiting++;

    if (shared->barrier_waiting == shared->thread_count) {
        shared->barrier_waiting = 0;
        shared->barrier_sense = !local_sense;
        pthread_cond_broadcast(&shared->barrier_cv);
    } else {
        while (shared->barrier_sense == local_sense)
            pthread_cond_wait(&shared->barrier_cv, &shared->barrier_lock);
    }

    pthread_mutex_unlock(&shared->barrier_lock);
}

static void relax_edge(int *candidates, const int *distance, struct edge edge) {
    if (distance[edge.source] != inf && distance[edge.source] + 1 < candidates[edge.destination]) {
        candidates[edge.destination] = distance[edge.source] + 1;
    }

    if (distance[edge.destination] != inf && distance[edge.destination] + 1 < candidates[edge.source]) {
        candidates[edge.source] = distance[edge.destination] + 1;
    }
}

static void merge_candidates(struct shared_state *shared) {
    int changed = 0;

    memcpy(shared->next_distance, shared->distance, (size_t)shared->vertex_count * sizeof *shared->distance);

    for (int vertex = 0; vertex < shared->vertex_count; vertex++) {
        int best = shared->next_distance[vertex];

        for (int thread = 0; thread < shared->thread_count; thread++) {
            int candidate = shared->private_dist[(size_t)thread * (size_t)shared->vertex_count + (size_t)vertex];
            if (candidate < best)
                best = candidate;
        }

        if (best < shared->next_distance[vertex]) {
            shared->next_distance[vertex] = best;
            changed = 1;
        }
    }

    memcpy(shared->distance, shared->next_distance, (size_t)shared->vertex_count * sizeof *shared->distance);
    shared->stop = !changed;
}

static void *worker_main(void *argument) {
    struct worker_arg *worker = argument;
    struct shared_state *shared = worker->shared;
    int *candidates = shared->private_dist + (size_t)worker->id * (size_t)shared->vertex_count;

    wait_for_start(shared);

    pthread_mutex_lock(&shared->start_lock);
    int aborted = shared->aborted;
    pthread_mutex_unlock(&shared->start_lock);
    if (aborted)
        return NULL;

    for (int pass = 0; pass < shared->vertex_count - 1; pass++) {
        for (int vertex = 0; vertex < shared->vertex_count; vertex++)
            candidates[vertex] = inf;

        size_t begin = ((size_t)shared->edge_count * (size_t)worker->id) / (size_t)shared->thread_count;
        size_t end = ((size_t)shared->edge_count * (size_t)(worker->id + 1)) / (size_t)shared->thread_count;

        for (size_t edge_index = begin; edge_index < end; edge_index++)
            relax_edge(candidates, shared->distance, shared->edges[edge_index]);

        // Phase 1: wait until every worker has relaxed its edges
        rendezvous(shared);

        if (worker->id == 0)
            merge_candidates(shared);

        // Phase 2: wait until thread 0 has updated distances
        rendezvous(shared);
        if (shared->stop)
            break;
    }
    return NULL;
}

static void destroy_shared_sync(struct shared_state *shared) {
    pthread_cond_destroy(&shared->barrier_cv);
    pthread_mutex_destroy(&shared->barrier_lock);
    pthread_cond_destroy(&shared->start_cv);
    pthread_mutex_destroy(&shared->start_lock);
}

int main(void) {
    int vertex_count, edge_count, source, thread_count;
    struct shared_state shared = {0};
    pthread_t *threads = NULL;
    struct worker_arg *arguments = NULL;
    int exit_code = EXIT_FAILURE;
    int created = 0;
    if (scanf("%d %d %d %d", &vertex_count, &edge_count, &source, &thread_count) != 4) {
        fprintf(stderr, "usage: V E N T\n");
        return EXIT_FAILURE;
    }

    if (vertex_count <= 0 || edge_count < 0 || source < 0 ||
        source >= vertex_count || thread_count <= 0) {
        fprintf(stderr, "invalid graph or thread parameters\n");
        return EXIT_FAILURE;
    }

    shared.vertex_count = vertex_count;
    shared.edge_count = edge_count;
    shared.thread_count = thread_count;
    shared.edges = calloc((size_t)edge_count, sizeof *shared.edges);
    if (edge_count > 0 && !shared.edges) {
        fprintf(stderr, "out of memory\n");
        goto cleanup;
    }

    for (int i = 0; i < edge_count; i++) {
        if (scanf("%d %d", &shared.edges[i].source, &shared.edges[i].destination) != 2 || shared.edges[i].source < 0 || shared.edges[i].source >= vertex_count || shared.edges[i].destination < 0 || shared.edges[i].destination >= vertex_count) {
            fprintf(stderr, "invalid edge\n");
            goto cleanup;
        }
    }

    if (!allocate_arrays(&shared)) {
        fprintf(stderr, "out of memory\n");
        goto cleanup;
    }
    initialise_distances(&shared, source);

    int inited = 0;
    if (pthread_mutex_init(&shared.start_lock, NULL) != 0)
        goto sync_init_failed;
    inited++;
    if (pthread_cond_init(&shared.start_cv, NULL) != 0)
        goto sync_init_failed;
    inited++;
    if (pthread_mutex_init(&shared.barrier_lock, NULL) != 0)
        goto sync_init_failed;
    inited++;
    if (pthread_cond_init(&shared.barrier_cv, NULL) != 0)
        goto sync_init_failed;
    inited++;

if (0) {
    sync_init_failed:
        fprintf(stderr, "could not initialise thread synchronisation\n");
        if (inited >= 3)
            pthread_mutex_destroy(&shared.barrier_lock);
        if (inited >= 2)
            pthread_cond_destroy(&shared.start_cv);
        if (inited >= 1)
            pthread_mutex_destroy(&shared.start_lock);
        goto cleanup_sync;
    }

    threads = calloc((size_t)thread_count, sizeof *threads);
    arguments = calloc((size_t)thread_count, sizeof *arguments);
    if (!threads || !arguments) {
        fprintf(stderr, "out of memory\n");
        goto abort_threads;
    }

    for (int id = 0; id < thread_count; id++) {
        arguments[id].shared = &shared;
        arguments[id].id = id;
        if (pthread_create(&threads[id], NULL, worker_main, &arguments[id]) != 0)
            break;
        created++;
    }

    pthread_mutex_lock(&shared.start_lock);
    if (created != thread_count) {
        shared.aborted = 1;
        shared.start = 1;
        pthread_cond_broadcast(&shared.start_cv);
        pthread_mutex_unlock(&shared.start_lock);
        fprintf(stderr, "could not create all requested threads\n");
        goto join_threads;
    }

    while (shared.ready_count < thread_count)
        pthread_cond_wait(&shared.start_cv, &shared.start_lock);
    shared.start = 1;
    pthread_cond_broadcast(&shared.start_cv);
    pthread_mutex_unlock(&shared.start_lock);

    for (int id = 0; id < thread_count; id++)
        pthread_join(threads[id], NULL);

    for (int vertex = 0; vertex < vertex_count; vertex++) {
        if (vertex > 0)
            putchar(' ');
        if (shared.distance[vertex] == inf)
            printf("-1");
        else
            printf("%d", shared.distance[vertex]);
    }
    putchar('\n');
    exit_code = EXIT_SUCCESS;
    goto cleanup_threads;
    
abort_threads:
    pthread_mutex_lock(&shared.start_lock);
    shared.aborted = 1;
    shared.start = 1;
    pthread_cond_broadcast(&shared.start_cv);
    pthread_mutex_unlock(&shared.start_lock);

join_threads:
    for (int id = 0; id < created; id++)
        pthread_join(threads[id], NULL);

cleanup_threads:
    free(arguments);
    free(threads);
    destroy_shared_sync(&shared);
    goto cleanup;

cleanup_sync:
    free(arguments);
    free(threads);

cleanup:
    free_shared(&shared);
    return exit_code;
}