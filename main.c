/* SPDX-License-Identifier: GPL-2.0-or-later */
/*****************************************************************************
  Copyright (c) 2006 EMC Corporation.
  Copyright (c) 2011 Factor-SPE

  Authors: Srinivas Aji <Aji_Srinivas@emc.com>
  Authors: Vitalii Demianets <dvitasgs@gmail.com>

******************************************************************************/

/* #define MISC_TEST_FUNCS */

#include <config.h>

#include <unistd.h>
#include <syslog.h>
#include <signal.h>
#include <stdbool.h>
#include <string.h>
#include <sys/types.h>

#include <errno.h>

#include "epoll_loop.h"
#include "bridge_ctl.h"
#include "netif_utils.h"
#include "packet.h"
#include "log.h"
#include "mstp.h"
#include "ctl_socket_server.h"
#include "driver.h"
#include "bridge_track.h"
#include "persistent_config.h"

#define APP_NAME    "mstpd"

static int print_to_syslog = 0;
int log_level = LOG_LEVEL_DEFAULT;

#ifdef MISC_TEST_FUNCS
static bool test_ports_trees_mesh(void);
#endif /* MISC_TEST_FUNCS */

volatile bool quit = false;

static void handle_signal(int sig)
{
    quit = true;
}

static void handle_sigusr1(int sig)
{
    log_level = LOG_LEVEL_DEBUG;
}

int signal_init(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sa.sa_flags = 0;

    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);

    sa.sa_handler = handle_sigusr1;
    sigaction(SIGUSR1, &sa, NULL);

    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    return 0;
}

static int sanity_check(void)
{
    bridge_identifier_t BridgeIdentifier;
    mst_configuration_identifier_t MST_ConfigurationIdentifier;

    TST(sizeof(BridgeIdentifier) == 8, -1);
    TST(sizeof(BridgeIdentifier.u) == 8, -1);
    TST(sizeof(BridgeIdentifier.s) == 8, -1);
    TST(sizeof(BridgeIdentifier.s.priority) == 2, -1);
    TST(sizeof(BridgeIdentifier.s.mac_address) == 6, -1);
    TST(sizeof(MST_ConfigurationIdentifier) == 51, -1);
    TST(sizeof(MST_ConfigurationIdentifier.a) == 51, -1);
    TST(sizeof(MST_ConfigurationIdentifier.s) == 51, -1);

#ifdef HMAC_MDS_TEST_FUNCTIONS
    TST(MD5TestSuite(), -1);
#endif /* HMAC_MDS_TEST_FUNCTIONS */
#ifdef MISC_TEST_FUNCS
    TST(test_ports_trees_mesh(), -1);
#endif /* MISC_TEST_FUNCS */

    INFO("Sanity checks succeeded");
    return 0;
}

int main(int argc, char *argv[])
{
    int c;
    int daemonize = 1;
    static const char *config_path = NULL;

    while((c = getopt(argc, argv, "Vdsc:v:")) != -1)
    {
        switch (c)
        {
            case 'c':
                config_path = optarg;
                break;
            case 'd':
                daemonize = 0;
                break;
            case 's':
                print_to_syslog = 1;
                break;
            case 'v':
            {
                char *end;
                long l;
                l = strtoul(optarg, &end, 0);
                if(*optarg == 0 || *end != 0 || l > LOG_LEVEL_MAX)
                {
                    ERROR("Invalid loglevel %s", optarg);
                    exit(1);
                }
                log_level = l;
                break;
            }
            case 'V':
                printf(PACKAGE_VERSION "\n");
                return 0;
            default:
                return -1;
        }
    }

    if(daemonize)
        print_to_syslog = 1;

    if(print_to_syslog)
        openlog(APP_NAME, LOG_PID, LOG_DAEMON);

    INFO("Version - " PACKAGE_VERSION);

    if (sanity_check() < 0)
	return EXIT_FAILURE;

    if(config_path && 0 != access(config_path, R_OK))
    {
        ERROR("Can't read configuration file %s: %s", config_path, strerror(errno));
        return EXIT_FAILURE;
    }

    const char *cfg = persistent_config_resolve(config_path);
    if(cfg)
    {
        if(0 != persistent_config_load(cfg))
        {
            if(config_path)
                ERROR("Couldn't load configuration file %s given with -c, "
                      "exiting. Fix the errors logged above.", cfg);
            else
                ERROR("Couldn't load default configuration file %s, "
                      "exiting. Fix the errors logged above or remove the "
                      "file to start with built-in defaults.", cfg);
            return EXIT_FAILURE;
        }
    }
    else
        INFO("No configuration file found, using defaults");

    if(daemonize)
    {
        FILE *f = fopen(MSTPD_PID_FILE, "w");
        if(!f)
        {
            ERROR("can't open "MSTPD_PID_FILE);
            return -1;
        }
        if(daemon(0, 0))
        {
            ERROR("can't daemonize");
            fclose(f);
            return -1;
        }
        fprintf(f, "%d", getpid());
        fclose(f);
    }

    TST(signal_init() == 0, -1);
    TST(driver_mstp_init() == 0, -1);
    TST(init_epoll() == 0, -1);
    TST(ctl_socket_init() == 0, -1);
    TST(packet_sock_init() == 0, -1);
    TST(netsock_init() == 0, -1);

    TST(init_bridge_ops() == 0, -1);

    c = epoll_main_loop(&quit);
    bridge_track_fini();
    ctl_socket_cleanup();
    driver_mstp_fini();

    return c;
}

/*********************** Logging *********************/

#include <stdarg.h>
#include <time.h>

/** Map an internal mstpd log level to a syslog(3) priority.
 * Lets syslog consumers such as journald filter messages by severity.
 * syslog has no priority below LOG_DEBUG, so all levels above
 * LOG_LEVEL_INFO, including LOG_LEVEL_STATE_MACHINE_TRANSITION, share it.
 * @param level Internal log level (one of the LOG_LEVEL_* constants).
 * @return LOG_ERR for LOG_LEVEL_ERROR, LOG_INFO for LOG_LEVEL_INFO;
 *         otherwise LOG_DEBUG.
 */
static int log_level_to_syslog_priority(int level)
{
    switch(level)
    {
        case LOG_LEVEL_ERROR:
            return LOG_ERR;
        case LOG_LEVEL_INFO:
            return LOG_INFO;
        default:
            /* LOG_LEVEL_DEBUG, LOG_LEVEL_STATE_MACHINE_TRANSITION and above */
            return LOG_DEBUG;
    }
}

/** Write a log message to stdout or syslog if the level is enabled.
 * @param level Internal log level used for filtering against log_level.
 * @param priority syslog(3) priority used when logging to syslog.
 * @param fmt printf-style format string.
 * @param ap Arguments for fmt.
 */
static void vlog_message(int level, int priority, const char *fmt, va_list ap)
{
    if(level > log_level)
        return;

    if(!print_to_syslog)
    {
        char logbuf[256];
        logbuf[255] = 0;
        time_t clock;
        struct tm *local_tm;
        time(&clock);
        local_tm = localtime(&clock);
        int l = strftime(logbuf, sizeof(logbuf) - 1, "%F %T ", local_tm);
        vsnprintf(logbuf + l, sizeof(logbuf) - l - 1, fmt, ap);
        printf("%s\n", logbuf);
    }
    else
    {
        vsyslog(priority, fmt, ap);
    }
}

void vDprintf(int level, const char *fmt, va_list ap)
{
    vlog_message(level, log_level_to_syslog_priority(level), fmt, ap);
}

void Dprintf(int level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vDprintf(level, fmt, ap);
    va_end(ap);
}

void Dprintf_warning(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_message(LOG_LEVEL_ERROR, LOG_WARNING, fmt, ap);
    va_end(ap);
}

/*********************** Testing *********************/
#ifdef MISC_TEST_FUNCS

#include <string.h>
#include <asm/byteorder.h>

static void printout_mesh(bridge_t *br)
{
    tree_t *tree;
    port_t *prt;
    per_tree_port_t *ptp;

    printf("Ports:\n");
    list_for_each_entry(prt, &br->ports, br_list)
    {
        printf(" %s(%03hX)", prt->sysdeps.name, __be16_to_cpu(prt->port_number));
        list_for_each_entry(ptp, &prt->trees, port_list)
            printf("->%03hX", __be16_to_cpu(ptp->MSTID));
        printf("\n");
    }

    printf("\nTrees:\n");
    list_for_each_entry(tree, &br->trees, bridge_list)
    {
        printf(" %03hX", __be16_to_cpu(tree->MSTID));
        list_for_each_entry(ptp, &tree->ports, tree_list)
            printf("->%s", ptp->port->sysdeps.name);
        printf("\n");
    }
    printf("\n");
}

static bool test_ports_trees_mesh(void)
{
    bridge_t *br = calloc(1, sizeof(*br));
    if(!br)
        return false;
    strcpy(br->sysdeps.name, "BR_TEST");
    br->sysdeps.macaddr[5] = 0xED;
    if(!MSTP_IN_bridge_create(br, br->sysdeps.macaddr))
    {
        free(br);
        return false;
    }

    port_t *prt[5];
    int i;

    for(i = 0; i < 5; ++i)
    {
        if(!(prt[i] = calloc(1, sizeof(port_t))))
            return false;
        prt[i]->bridge = br;
    }

    if(!MSTP_IN_create_msti(br, 0xF91))
    {
error_exit:
        MSTP_IN_delete_bridge(br);
        free(br);
        return false;
    }
    if(!MSTP_IN_create_msti(br, 0xE10))
        goto error_exit;

    strcpy(prt[0]->sysdeps.name, "PRT_10C");
    if(!MSTP_IN_port_create_and_add_tail(prt[0], 0x10C))
        goto error_exit;

    strcpy(prt[1]->sysdeps.name, "PRT_001");
    if(!MSTP_IN_port_create_and_add_tail(prt[1], 0x001))
        goto error_exit;

    strcpy(prt[2]->sysdeps.name, "PRT_C01");
    if(!MSTP_IN_port_create_and_add_tail(prt[2], 0xC01))
        goto error_exit;

    if(!MSTP_IN_create_msti(br, 0xE12))
        goto error_exit;
    if(!MSTP_IN_create_msti(br, 0x001))
        goto error_exit;

    strcpy(prt[3]->sysdeps.name, "PRT_002");
    if(!MSTP_IN_port_create_and_add_tail(prt[3], 0x002))
        goto error_exit;
    strcpy(prt[4]->sysdeps.name, "PRT_003");
    if(!MSTP_IN_port_create_and_add_tail(prt[4], 0x003))
        goto error_exit;

    if(!MSTP_IN_create_msti(br, 0x005))
        goto error_exit;

    printout_mesh(br);

    MSTP_IN_delete_port(prt[1]);
    if(!MSTP_IN_delete_msti(br, 0xE12))
        goto error_exit;
    MSTP_IN_delete_port(prt[3]);
    if(!MSTP_IN_delete_msti(br, 0x005))
        goto error_exit;

    printout_mesh(br);

    if(!MSTP_IN_create_msti(br, 0x102))
        goto error_exit;
    strcpy(prt[1]->sysdeps.name, "PRT_504");
    if(!MSTP_IN_port_create_and_add_tail(prt[1], 0x504))
        goto error_exit;

    if(!MSTP_IN_create_msti(br, 0x105))
        goto error_exit;
    strcpy(prt[3]->sysdeps.name, "PRT_777");
    if(!MSTP_IN_port_create_and_add_tail(prt[3], 0x777))
        goto error_exit;

    printout_mesh(br);

    MSTP_IN_delete_bridge(br);
    free(br);
    return true;
}
#endif /* MISC_TEST_FUNCS */
