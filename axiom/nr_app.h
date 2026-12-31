/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This file contains functions to manage applications.
 *
 * Every transaction reports data to one application structure. If this
 * application has multiple names (eg "app1;app2;app3") this data may be split
 * across multiple applications within the New Relic backend, but the agent and
 * daemon are oblivious to this. Applications are used in the agent and daemon.
 * This header defines both, as the same structure is used.
 */
#ifndef NR_APP_HDR
#define NR_APP_HDR

#include <stdint.h>
#include <sys/types.h>

#include "nr_app_harvest.h"
#include "nr_php_packages.h"
#include "nr_rules.h"
#include "nr_segment_terms.h"
#include "util_hashmap.h"
#include "util_random.h"
#include "util_threads.h"

/*
 * License size and formatters to print externally visible licenses.
 */
#define NR_LICENSE_SIZE 40
#define NR_PRINTABLE_LICENSE_WINDOW_SIZE 2
#define NR_PRINTABLE_LICENSE_WINDOW \
  "%." NR_STR2(NR_PRINTABLE_LICENSE_WINDOW_SIZE) "s"
#define NR_PRINTABLE_LICENSE_FMT \
  NR_PRINTABLE_LICENSE_WINDOW "..." NR_PRINTABLE_LICENSE_WINDOW
#define NR_PRINTABLE_LICENSE_PREFIX_START 0
#define NR_PRINTABLE_LICENSE_SUFFIX_START \
  (NR_LICENSE_SIZE - NR_PRINTABLE_LICENSE_WINDOW_SIZE)

/*
 * Application Locking
 *
 * At no time should a thread hold a pointer to an unlocked application,
 * except as noted below. Therefore, all app pointer function parameters and
 * return values must be locked. When a thread wants to acquire a locked
 * application, it must use one of the functions below. This is to ensure that
 * no thread tries to lock an app which has been reclaimed. Threads that wish
 * to hold a reference to an unlocked application should instead hold an
 * agent_run_id.
 *
 * Exceptions: the following hold a pointer to an unlocked application. Both
 * are safe only because applications are never removed from the list or freed
 * before nr_applist_destroy, which runs at module shutdown, after request
 * threads have stopped. Anything that removes or frees applications earlier
 * must first remove these exceptions.
 *
 *  - nr_agent_find_or_add_app unlocks the application while it sleeps between
 *    daemon queries, so that other threads can use the application and the
 *    application list meanwhile, and locks it again before it reads the
 *    application's state.
 *  - A transaction unlocks the application after nr_txn_begin and keeps the
 *    pointer (NRPRG_SHARED(app)) for the rest of the request. It later reads
 *    fields of the application without the lock.
 *
 * Only the pointer itself and the fields set when the application is created
 * (such as entity_name and host_name) are safe to read without the lock. All
 * other fields, such as entity_guid, connect_reply, agent_run_id and the
 * rules, are freed and replaced when a CONNECTED appinfo reply is processed
 * (nr_cmd_appinfo_process_reply), possibly on another thread, so they must
 * only be read with the lock held. Some readers in the agent still read them
 * without it.
 *
 * NOTE: This app limit should match the daemon's app limit set in limits.go.
 */
#define NR_APP_LIMIT 250

/*
 * The fields in nr_app_info_t come from local configuration.  This is the
 * information which is sent up to the collector during the connect command.
 */
typedef struct _nr_app_info_t {
  int high_security;    /* Indicates if high security been set locally for this
                           application */
  char* license;        /* License key provided */
  nrobj_t* settings;    /* New Relic settings */
  nrobj_t* environment; /* Application environment */
  nrobj_t* labels;      /* Labels for Language Agents */
  nrobj_t* metadata;    /* Environment provided metadata for Language Agents */
  char* host_display_name;  /* Optional user-provided host name for UI */
  char* lang;               /* Language */
  char* version;            /* Version */
  char* appname;            /* Application name */
  char* redirect_collector; /* Collector proxy used for redirect command */
  char*
      security_policies_token; /* LASP (Language Agent Security Policy) token */
  nrobj_t*
      supported_security_policies; /* list of supported security policies */
  char* trace_observer_host;       /* 8T trace observer host */
  uint16_t trace_observer_port;    /* 8T trace observer port */
  uint64_t span_queue_size;        /* 8T span queue size (for the daemon) */
  uint64_t span_events_max_samples_stored; /* maximum number of spans per min (for the
                                              daemon) */
  uint64_t log_events_max_samples_stored;  /* maximum number of log events per min (for
                                              the  daemon) */
  uint64_t custom_events_max_samples_stored; /* maximum number of custom events per min (for
                                              the  daemon) */
  char* docker_id;          /* Docker container ID */
} nr_app_info_t;

/*
 * Calculated limits for event types per HARVEST.
 */
typedef struct _nr_app_limits_t {
  int analytics_events;
  int custom_events;
  int error_events;
  int span_events;
  int log_events;
} nr_app_limits_t;

typedef struct _nrapp_t {
  nr_app_info_t info;
  int state;                /* Connection state */
  char* plicense;           /* Printable license (abbreviated for security) */
  char* agent_run_id;       /* The collector's agent run ID; assigned from the
                               New Relic backend */
  char* host_name;          /* Local host name reported to the daemon */
  char* entity_name;        /* Entity name related to this application */
  char* entity_guid;        /* Entity guid related to this application */
  time_t last_daemon_query; /* Used by agent: Last time we queried daemon about
                               this app */
  int failed_daemon_query_count; /* Used by agent: Number of times daemon query
                                    has not returned valid */
  bool connect_wait_done; /* Used by agent: A transaction start has finished
                             its wait for this app to connect, so later ones
                             don't wait (see nr_agent_find_or_add_app) */
  nrrules_t* url_rules; /* From New Relic backend - rules for txn path. Only
                           used by agent. */
  nrrules_t* txn_rules; /* From New Relic backend - rules for full txn metric
                           name. Only used by agent. */
  nr_segment_terms_t*
      segment_terms; /* From New Relic backend - rules for transaction segment
                        terms. Only used by agent. */
  nrobj_t*
      connect_reply; /* From New Relic backend - Full connect command reply */
  nrobj_t* security_policies; /* from Daemon - full security policies map
                                 obtained from Preconnect */
  nrthread_mutex_t app_lock;  /* Serialization lock */
  nr_app_harvest_config_t adaptive_sampling_config; /* Adaptive sampling config
                                                       from daemon; updated on
                                                       every appinfo reply */

  /*
   * The following fields are per-thread state, keyed by (uint64_t)nr_gettid().
   * Each holds one entry per thread that has touched this app.
   *
   * Concurrency contract:
   *  - app_lock MUST be held around get-or-create (map insert, and any
   *    eviction its owner check does) and around eviction, for all of these
   *    maps — the hashmap's internal structure is not thread-safe against
   *    concurrent changes of *different* keys by *different* threads.
   *  - Reading/writing an already-fetched entry's VALUE is lock-free IFF no
   *    code path ever mutates a different thread's entry:
   *      - rnd_map: lock-free-safe. No cross-thread mutator exists.
   *      - composer_map: lock-free-safe as of this writing. If a
   *        reconnect-triggered reset is ever added for this field, this
   *        breaks — re-audit every access site under app_lock at that point.
   *      - harvest_map: NOT lock-free-safe. nr_app_update_harvest_config()
   *        resets every thread's entry on connect/reconnect via
   *        nr_hashmap_apply(), a cross-thread mutation. Do not add lock-free
   *        value access for this field without accounting for that reset.
   *  - Moral: don't copy the lock-free pattern from one field to another
   *    without checking whether THAT field has a bulk cross-thread mutator.
   *
   * A tid can be reused by a new thread after the old one exits, and if the
   * old thread's eviction never ran, its entries are still here. Each
   * get-or-create first calls nr_app_tid_maps_check_owner(), which uses
   * tid_owner_map to tell the two threads apart and evicts the old entries.
   * tid_owner_map is only touched by that check, eviction and destroy, all
   * under app_lock.
   */
  nr_hashmap_t* harvest_map;
  nr_hashmap_t* rnd_map;
  nr_hashmap_t* composer_map;
  nr_hashmap_t* tid_owner_map; /* tid -> owning thread incarnation */

  /* The limits are set based on the event harvest configuration provided in
   * the connect reply. They do not reflect any agent side configuration.
   * The exception are the span_event and log_event which is negotiated with the
   * backend. */
  nr_app_limits_t limits;
} nrapp_t;

typedef enum _nrapptype_t {
  NR_APP_INVALID = -1, /* The app has an invalid license key */
  NR_APP_UNKNOWN = 0,  /* The app has not yet been connected to the New Relic
                          backend */
  NR_APP_OK = 1        /* The app is connected and valid */
} nrapptype_t;

typedef struct _nrapplist_t {
  int num_apps;
  nrapp_t** apps;
  nrthread_mutex_t applist_lock;
} nrapplist_t;

/*
 * Purpose : Create a new application list.
 *
 * Returns : A pointer to an unlocked newly allocated app list on success, and
 *           NULL on failure.
 */
extern nrapplist_t* nr_applist_create(void);

/*
 * Purpose : Destroy of the global application list, destroying all of
 *           the applications stored within.
 */
extern void nr_applist_destroy(nrapplist_t** applist_ptr);

/*
 * Purpose : Determine if the given agent run ID refers to a valid
 *           application.
 *
 * Params  : 1. The list of applications unlocked.
 *           2. The agent run ID.
 *
 * Returns : A locked application on success and 0 otherwise.
 *
 * Locking : Returns the application locked, if one is returned.
 *
 * Note    : For this function to return an application, two conditions must be
 *           met:  The agent_run_id must be valid and refer to an application
 *           AND that application must be valid (connected).
 */
extern nrapp_t* nr_app_verify_id(nrapplist_t* applist,
                                 const char* agent_run_id);

/*
 * Purpose : Search for an application within the agent. If the application
 *           does not yet exist within the account, add it, and query the
 *           daemon, which in turn will either return the known application
 *           information (if the daemon previously knew about the application)
 *           or return unknown, and connect the application with the New Relic
 *           backend.
 *
 * Params  : 1. The application list unlocked.
 *           2. The application information.
 *           3. An agent-specific callback function whose purpose it is to
 *              provide the settings hash upon app creation.
 *           4. Specifies the maximum time to wait for a connection to be
 *              established; a value of 0 causes the method to make only one
 *              attempt at connecting to the daemon. The wait applies only
 *              until a call for this application has returned, connected or
 *              not; later calls make one attempt.
 *
 * Returns : A pointer to the locked valid application if it, or NULL if the
 *           application is unknown or invalid, or if there was any form of
 *           error.
 *
 * Notes   : This function is called by the agent when a transaction starts and
 *           the desired application is known. It may ultimately result in an
 *           APPINFO command being sent to the daemon, which in turn will
 *           either return the known application info from its cache or begin
 *           the process of querying the application from the New Relic backend.
 */
extern nrapp_t* nr_agent_find_or_add_app(nrapplist_t* applist,
                                         const nr_app_info_t* info,
                                         nrobj_t* (*settings_callback_fn)(void),
                                         nrtime_t timeout);

/*
 * Purpose : Search for an existing application matching the given app
 *           info, without creating one if no match is found.
 *
 * Params  : 1. The application list unlocked.
 *           2. The application information.
 *
 * Returns : A pointer to the locked matching application, or NULL if no
 *           match was found or the parameters were invalid.
 *
 * Locking : Returns the application locked, if one is returned; the caller
 *           must unlock it.
 */
extern nrapp_t* nr_app_find_locked(nrapplist_t* applist,
                                   const nr_app_info_t* info);

/*
 * Purpose : Create and return a sanitized/obfuscated version of the license
 *           for use in the phpinfo and log files.
 *
 * Params  : 1. The raw license.
 *
 * Returns : A newly allocated string containing the printable license.
 */
extern char* nr_app_create_printable_license(const char* license);

/*
 * Purpose : Free all app info structure fields.
 */
extern void nr_app_info_destroy_fields(nr_app_info_t* info);

/*
 * Purpose : Return the primary app name, given an app name string that may
 *           include rollups.
 *
 * Params  : 1. The app name(s) string.
 *
 * Returns : A newly allocated string containing the primary app name.
 */
extern char* nr_app_get_primary_app_name(const char* appname);

/*
 * Purpose : Decides whether the daemon should be queried for appinfo,
 *           and if so, does the work of querying the daemon.  Function may
 *           change app->state.
 *
 *           Used by agents to ensure they have the latest "state of the world"
 *           from the daemon (has daemon disconnected, etc.)
 *
 * Params  : 1. The application
 *           2. The current time
 *
 * Returns : Returns true is appinfo was queried, false if it was not
 */
bool nr_app_consider_appinfo(nrapp_t* app, time_t now);

/*
 * Purpose : Return the entity name related to the given application.
 *
 * Params  : 1. The application
 *
 * Returns : An entity name. A string bound to the lifetime of the given
 *           application.
 */
extern const char* nr_app_get_entity_name(const nrapp_t* app);

/*
 * Purpose : Return the entity type of the given application.
 *
 *           For agents, this always is the string "SERVICE".
 *
 * Params  : 1. The application
 *
 * Returns : An entity type. A string bound to the lifetime of the given
 *           application.
 */
extern const char* nr_app_get_entity_type(const nrapp_t* app);

/*
 * Purpose : Return the entity guid related to the given application.
 *
 * Params  : 1. The application
 *
 * Returns : An entity guid. A string bound to the lifetime of the given
 *           application.
 */
extern const char* nr_app_get_entity_guid(const nrapp_t* app);

/*
 * Purpose : Return the host name related to the given application.
 *
 * Params  : 1. The application
 *
 * Returns : A host name. A string bound to the lifetime of the given
 *           application.
 */
extern const char* nr_app_get_host_name(const nrapp_t* app);

/*
 * Purpose : Destructor for nr_app_harvest_stats_t values stored in
 *           harvest_map.  For use as nr_hashmap_create dtor argument.
 *
 * Params  : 1. The stats pointer to free.
 */
extern void nr_app_harvest_stats_dtor(nr_app_harvest_stats_t* stats);

/*
 * Purpose : Update the harvest config from a daemon connect reply and, if
 *           connect_timestamp or frequency changed, reset per-thread harvest
 *           stats in harvest_map so next_harvest is recalculated.  Must be
 *           called with app->app_lock held.
 *
 * Params  : 1. The application.
 *           2. The new connect timestamp.
 *           3. The new harvest frequency.
 *           4. The new sampling target.
 */
extern void nr_app_update_harvest_config(nrapp_t* app,
                                          nrtime_t connect_timestamp,
                                          nrtime_t frequency,
                                          uint16_t sampling_target);

/*
 * Purpose : Return the harvest struct for the calling thread, creating an
 *           entry if this thread has not been seen before.  Must be called
 *           with app->app_lock held.
 *
 *           The key must be the calling thread's own tid. Entries left under
 *           it by an earlier thread with the same tid are evicted first (see
 *           nr_app_tid_maps_check_owner()), so passing another live thread's
 *           tid would evict entries that thread is using.
 *
 * Params  : 1. The application.
 *           2. The thread key: (uint64_t)nr_gettid().
 *
 * Returns : Pointer to the per-thread harvest, or NULL on allocation failure.
 */
extern nr_app_harvest_stats_t* nr_app_get_or_create_thread_harvest(
    nrapp_t* app,
    uint64_t key);

/*
 * Purpose : Destructor for nr_random_t values stored in rnd_map.
 *           For use as nr_hashmap_create dtor argument.
 *
 * Params  : 1. The rnd pointer to free.
 */
extern void nr_app_rnd_dtor(nr_random_t* rnd);

/*
 * Purpose : Return the RNG for the calling thread, creating and seeding one
 *           if this thread has not been seen before.  Must be called with
 *           app->app_lock held.
 *
 *           The key must be the calling thread's own tid. Entries left under
 *           it by an earlier thread with the same tid are evicted first (see
 *           nr_app_tid_maps_check_owner()), so passing another live thread's
 *           tid would evict entries that thread is using.
 *
 * Params  : 1. The application.
 *           2. The thread key: (uint64_t)nr_gettid().
 *
 * Returns : Pointer to the per-thread RNG, or NULL on allocation failure.
 */
extern nr_random_t* nr_app_get_or_create_thread_rnd(nrapp_t* app,
                                                     uint64_t key);

/*
 * Composer package-detection status for a single (app, thread) attempt.
 * Lives here (not nr_txn.h) because nr_txn.h includes nr_app.h, and this
 * type is now embedded in nr_composer_thread_entry_t, returned by
 * nr_app_get_or_create_thread_composer_entry() below.
 */
typedef enum {
  NR_COMPOSER_API_STATUS_UNSET = 0,
  NR_COMPOSER_API_STATUS_INVALID_USE = 1,
  NR_COMPOSER_API_STATUS_INIT_FAILURE = 2,
  NR_COMPOSER_API_STATUS_CALL_FAILURE = 3,
  NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED = 4,
  NR_COMPOSER_API_STATUS_INVALID_RESULT = 5,
} nr_composer_api_status_t;

/*
 * Per-(app, thread) Composer detection state, stored in composer_map.
 * status/packages/epoch/last_sent_epoch are only safe to mutate under
 * app->app_lock. Three lock-free exceptions, all resting on the same
 * same-owning-thread-only invariant (an entry is keyed by
 * (uint64_t)nr_gettid(), so no thread other than the one that owns it ever
 * touches it):
 *   1. A txn's own read/mark-sent of its own entry's epoch/packages/
 *      last_sent_epoch via nr_txn_pull_composer_packages()/
 *      nr_txn_mark_composer_packages_sent() — see nr_txn.h for why that
 *      path needs no lock.
 *   2. The Composer-scan write in nr_composer_handle_autoload()
 *      (agent/lib_composer.c), which mutates status/packages/epoch once it
 *      has resolved the entry (with or without a txn) — see the comment at
 *      that write site for why that path needs no lock either.
 *   3. A discarded txn's advance of its own entry's last_sent_epoch via
 *      nr_txn_discard_composer_packages() — see nr_txn.h for why that path
 *      needs no lock either; same rationale as exception 1.
 */
typedef struct {
  nr_composer_api_status_t status; /* unchanged semantics: gates whether a
                                       scan is attempted at all */
  nr_php_packages_t* packages;     /* latest known snapshot; NULL until
                                       first successful scan; never
                                       destroyed as part of send/consume,
                                       only on rescan-overwrite or eviction */
  uint64_t epoch;                  /* bumped every time `packages` is
                                       overwritten by a scan */
  uint64_t last_sent_epoch;        /* epoch as of the last txn that reached
                                       the transmit call with this epoch
                                       still current (i.e. no newer scan had
                                       overwritten `packages` since that txn
                                       pulled); bumped unconditionally at
                                       that point regardless of transmit
                                       success/failure -- NOT gated on
                                       confirmed delivery */
} nr_composer_thread_entry_t;

/*
 * Purpose : Destructor for nr_composer_thread_entry_t values stored in
 *           composer_map. For use as nr_hashmap_create dtor argument.
 *
 * Params  : 1. The entry pointer to free.
 */
extern void nr_app_composer_entry_dtor(nr_composer_thread_entry_t* entry);

/*
 * Purpose : Return the Composer detection entry for the calling thread,
 *           creating one initialized to NR_COMPOSER_API_STATUS_UNSET (with
 *           no packages, epoch 0, last_sent_epoch 0) if this thread has not
 *           been seen before. Must be called with app->app_lock held.
 *
 *           The key must be the calling thread's own tid. Entries left under
 *           it by an earlier thread with the same tid are evicted first (see
 *           nr_app_tid_maps_check_owner()), so passing another live thread's
 *           tid would evict entries that thread is using.
 *
 * Params  : 1. The application.
 *           2. The thread key: (uint64_t)nr_gettid().
 *
 * Returns : Pointer to the per-thread entry, or NULL on allocation failure.
 */
extern nr_composer_thread_entry_t* nr_app_get_or_create_thread_composer_entry(
    nrapp_t* app,
    uint64_t key);

/*
 * Purpose : Remove one thread's entry from harvest_map, rnd_map, and
 *           composer_map, and its tid_owner_map record. Called when a
 *           thread exits, and by nr_app_tid_maps_check_owner() when it finds
 *           a stale owner. Must be called with app->app_lock held.
 *
 *           The owning thread uses its entries without the lock, so the lock
 *           alone doesn't make this safe: the owner must be either the
 *           calling thread, with no entry pointers still in use, or a thread
 *           that has already exited.
 *
 * Params  : 1. The application.
 *           2. The thread key: (uint64_t)nr_gettid().
 */
extern void nr_app_tid_maps_evict(nrapp_t* app, uint64_t tid);

/*
 * Purpose : Make sure a tid's entries in the per-thread maps belong to the
 *           calling thread. If an earlier thread with the same tid created
 *           them and exited without evicting them, evict them now. Called at
 *           the start of each get-or-create function. Must be called with
 *           app->app_lock held. The tid must be the calling thread's own tid.
 *
 * Params  : 1. The application.
 *           2. The thread key: (uint64_t)nr_gettid().
 */
extern void nr_app_tid_maps_check_owner(nrapp_t* app, uint64_t tid);

#endif /* NR_APP_HDR */
