/*
 * msi-ambilight command line front end.
 *
 * "msi-ambilight" runs in the foreground (suitable for a compositor or
 * session autostart).  The start/stop/status/toggle subcommands manage a
 * background instance without any shell helper.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "msi_ambilight.h"
#include "msi_ambilight_wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>

static const char *program_name = "msi-ambilight";
static volatile sig_atomic_t stop_requested = 0;

/* ------------------------------------------------------------------ */
/* helpers                                                            */
/* ------------------------------------------------------------------ */

static void sleep_ms(long milliseconds)
{
    struct timespec delay;

    delay.tv_sec  = milliseconds / 1000;
    delay.tv_nsec = (milliseconds % 1000) * 1000000L;
    nanosleep(&delay, NULL);
}

static void on_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static int install_signal_handlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);

    if(sigaction(SIGINT, &action, NULL) != 0 ||
       sigaction(SIGTERM, &action, NULL) != 0)
    {
        return -1;
    }
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

static int parse_int(const char *text, int *value)
{
    char *end = NULL;
    long  parsed;

    if(!text || !*text)
    {
        return -1;
    }

    errno = 0;
    parsed = strtol(text, &end, 10);
    if(errno != 0 || end == text || *end != '\0' ||
       parsed < INT_MIN || parsed > INT_MAX)
    {
        return -1;
    }

    *value = (int)parsed;
    return 0;
}

static int parse_double(const char *text, double *value)
{
    char *end = NULL;
    double parsed;

    if(!text || !*text)
    {
        return -1;
    }

    errno = 0;
    parsed = strtod(text, &end);
    if(errno != 0 || end == text || *end != '\0')
    {
        return -1;
    }

    *value = parsed;
    return 0;
}

static void runtime_path(const char *suffix, char *buffer, size_t size)
{
    const char *directory = getenv("XDG_RUNTIME_DIR");

    if(directory && *directory)
    {
        snprintf(buffer, size, "%s/msi-ambilight.%s", directory, suffix);
    }
    else
    {
        snprintf(buffer, size, "/tmp/msi-ambilight-%lu.%s",
                 (unsigned long)getuid(), suffix);
    }
}

static void log_path(char *buffer, size_t size)
{
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home  = getenv("HOME");

    if(cache && *cache)
    {
        snprintf(buffer, size, "%s/msi-ambilight.log", cache);
    }
    else if(home && *home)
    {
        snprintf(buffer, size, "%s/.cache/msi-ambilight.log", home);
    }
    else
    {
        snprintf(buffer, size, "/tmp/msi-ambilight-%lu.log",
                 (unsigned long)getuid());
    }
}

static pid_t read_pid_file(void)
{
    char  path[512];
    FILE *file;
    long  pid;

    runtime_path("pid", path, sizeof(path));
    file = fopen(path, "re");
    if(!file)
    {
        return -1;
    }

    if(fscanf(file, "%ld", &pid) != 1 || pid <= 0)
    {
        fclose(file);
        return -1;
    }
    fclose(file);
    return (pid_t)pid;
}

static int process_is_ours(pid_t pid)
{
    char  path[64];
    char  command[512];
    FILE *file;
    size_t length;

    if(pid <= 0 || kill(pid, 0) != 0)
    {
        return 0;
    }

    snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
    file = fopen(path, "re");
    if(!file)
    {
        return 1; /* no /proc: trust kill(0) */
    }

    length = fread(command, 1, sizeof(command) - 1, file);
    fclose(file);
    command[length] = '\0';

    return strstr(command, "msi-ambilight") != NULL;
}

static pid_t running_pid(void)
{
    char  pid_path[512];
    pid_t pid = read_pid_file();

    if(pid <= 0)
    {
        return -1;
    }
    if(!process_is_ours(pid))
    {
        runtime_path("pid", pid_path, sizeof(pid_path));
        unlink(pid_path);
        return -1;
    }
    return pid;
}

static int write_pid_file(void)
{
    char path[512];
    char text[32];
    int  length;
    int  fd;

    runtime_path("pid", path, sizeof(path));
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if(fd < 0)
    {
        return -1;
    }

    length = snprintf(text, sizeof(text), "%ld\n", (long)getpid());
    if(length < 0 || write(fd, text, (size_t)length) != length)
    {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

static void remove_pid_file(void)
{
    char path[512];
    pid_t pid = read_pid_file();

    if(pid == getpid())
    {
        runtime_path("pid", path, sizeof(path));
        unlink(path);
    }
}

static int acquire_lock(void)
{
    char path[512];
    int  fd;

    runtime_path("lock", path, sizeof(path));
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if(fd < 0)
    {
        return -1;
    }
    if(flock(fd, LOCK_EX | LOCK_NB) != 0)
    {
        close(fd);
        errno = EWOULDBLOCK;
        return -1;
    }
    return fd; /* keep open for the lifetime of the daemon */
}

static int self_path(char *buffer, size_t size)
{
    ssize_t length = readlink("/proc/self/exe", buffer, size - 1);

    if(length < 0 || (size_t)length >= size - 1)
    {
        return -1;
    }
    buffer[length] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ */
/* help                                                               */
/* ------------------------------------------------------------------ */

static void usage(FILE *stream)
{
    fprintf(stream,
        "usage:\n"
        "  %s [options]              run in the foreground\n"
        "  %s start [options]        start a background instance\n"
        "  %s stop                   stop the background instance\n"
        "  %s restart [options]      restart the background instance\n"
        "  %s toggle [options]       toggle the background instance\n"
        "  %s status                 print running/stopped\n"
        "  %s --test                 identify zones: 1 red, 2 green, 3 blue, 4 white\n"
        "  %s --off                  turn the backlight off\n"
        "  %s --restore              apply restore_colors and exit\n"
        "\n"
        "options:\n"
        "  --fps N            capture rate, 1-60 (default 20)\n"
        "  --brightness N     maximum brightness 0-100 (default 70)\n"
        "  --saturation F     saturation boost (default 1.25)\n"
        "  --smoothing F      temporal smoothing 0-0.95 (default 0.70)\n"
        "  --threshold N      per-channel change needed to resend (default 3)\n"
        "  --reverse          mirror zone order\n"
        "  --y-invert         force bottom-up frames\n"
        "  --output NAME      Wayland output name (default: first output)\n"
        "  --device PATH      hidraw device (default: auto-detect)\n"
        "  --config PATH      configuration file (default: user config)\n"
        "  --no-config        ignore the configuration file\n"
        "  --version          print version and exit\n"
        "  --help, -h         print this help and exit\n"
        "\n"
        "The same binary is installed as msi-ambilight-toggle for compatibility.\n",
        program_name, program_name, program_name, program_name, program_name,
        program_name, program_name, program_name, program_name);
}

/* ------------------------------------------------------------------ */
/* run and actions                                                    */
/* ------------------------------------------------------------------ */

typedef struct cli_options
{
    msa_config config;
    int        test;
    int        off;
    int        restore_only;
    int        help;
    int        version;
} cli_options;

static int parse_options(int argc, char **argv, cli_options *options)
{
    const char *config_path = NULL;
    int         no_config = 0;
    int         explicit_config = 0;
    int         i;

    memset(options, 0, sizeof(*options));
    msa_config_init(&options->config);

    for(i = 0; i < argc; i++)
    {
        if(!strcmp(argv[i], "--config"))
        {
            if(i + 1 >= argc)
            {
                fprintf(stderr, "%s: --config needs a path\n", program_name);
                return -1;
            }
            config_path = argv[++i];
            explicit_config = 1;
        }
        else if(!strcmp(argv[i], "--no-config"))
        {
            no_config = 1;
        }
    }

    if(!no_config)
    {
        int result = msa_config_load(&options->config, config_path);
        if(result != 0)
        {
            if(explicit_config)
            {
                fprintf(stderr, "%s: cannot read config '%s'\n",
                        program_name, config_path);
                return -1;
            }
            fprintf(stderr, "%s: warning: config could not be parsed\n",
                    program_name);
        }
    }

    for(i = 0; i < argc; i++)
    {
        const char *argument = argv[i];
        const char *value = NULL;
        int         bad_value = 0;

        if(!strcmp(argument, "--config"))
        {
            i++;
        }
        else if(!strcmp(argument, "--no-config"))
        {
            /* handled above */
        }
        else if(!strcmp(argument, "--test"))
        {
            options->test = 1;
        }
        else if(!strcmp(argument, "--off"))
        {
            options->off = 1;
        }
        else if(!strcmp(argument, "--restore"))
        {
            options->restore_only = 1;
        }
        else if(!strcmp(argument, "--reverse"))
        {
            options->config.reverse = 1;
        }
        else if(!strcmp(argument, "--y-invert"))
        {
            options->config.y_invert = 1;
        }
        else if(!strcmp(argument, "--help") || !strcmp(argument, "-h"))
        {
            options->help = 1;
        }
        else if(!strcmp(argument, "--version"))
        {
            options->version = 1;
        }
        else if(!strcmp(argument, "--fps") ||
                !strcmp(argument, "--brightness") ||
                !strcmp(argument, "--saturation") ||
                !strcmp(argument, "--smoothing") ||
                !strcmp(argument, "--threshold") ||
                !strcmp(argument, "--output") ||
                !strcmp(argument, "--device"))
        {
            if(i + 1 >= argc)
            {
                fprintf(stderr, "%s: %s needs a value\n", program_name,
                        argument);
                return -1;
            }
            value = argv[++i];

            if(!strcmp(argument, "--fps"))
            {
                bad_value = parse_int(value, &options->config.fps) != 0;
            }
            else if(!strcmp(argument, "--brightness"))
            {
                bad_value = parse_int(value, &options->config.brightness) != 0;
            }
            else if(!strcmp(argument, "--saturation"))
            {
                bad_value =
                    parse_double(value, &options->config.saturation) != 0;
            }
            else if(!strcmp(argument, "--smoothing"))
            {
                bad_value =
                    parse_double(value, &options->config.smoothing) != 0;
            }
            else if(!strcmp(argument, "--threshold"))
            {
                bad_value = parse_int(value, &options->config.threshold) != 0;
            }
            else if(!strcmp(argument, "--output"))
            {
                snprintf(options->config.output,
                         sizeof(options->config.output), "%s", value);
            }
            else
            {
                snprintf(options->config.device,
                         sizeof(options->config.device), "%s", value);
            }

            if(bad_value)
            {
                fprintf(stderr, "%s: invalid value '%s' for %s\n",
                        program_name, value, argument);
                return -1;
            }
        }
        else
        {
            fprintf(stderr, "%s: unknown option '%s'\n", program_name,
                    argument);
            return -1;
        }
    }

    msa_config_validate(&options->config);
    return 0;
}

static void run_test(msa_device *device)
{
    static const msa_rgb colors[MSA_ZONE_COUNT] =
    {
        { 255, 0,   0   },
        { 0,   255, 0   },
        { 0,   0,   255 },
        { 255, 255, 255 },
    };
    int zone;

    printf("Lighting each zone for 1.5 s: zone 1 red, 2 green, 3 blue, 4 white\n");
    fflush(stdout);
    for(zone = 0; zone < MSA_ZONE_COUNT; zone++)
    {
        msa_device_set_zone(device, zone, colors[zone]);
        sleep_ms(1500);
    }
    printf("done\n");
}

static int apply_restore(msa_device *device, const msa_config *config,
                         int quiet)
{
    if(!config->restore)
    {
        if(!quiet)
        {
            fprintf(stderr, "%s: restore_colors is not set\n", program_name);
        }
        return quiet ? 0 : 1;
    }
    return msa_device_set_all(device, config->restore_colors) == 0 ? 0 : 1;
}

static void apply_restore_fallback(void)
{
    msa_config  config;
    msa_device *device;
    char        error[256];

    msa_config_init(&config);
    if(msa_config_load(&config, NULL) != 0 || !config.restore)
    {
        return;
    }

    device = msa_device_open(config.device[0] ? config.device : NULL,
                             error, sizeof(error));
    if(!device)
    {
        return;
    }
    apply_restore(device, &config, 1);
    msa_device_close(device);
}

static int run_sync(const msa_config *config)
{
    char         error[512];
    msa_device  *device;
    msa_capture *capture;
    msa_renderer *renderer;
    msa_sync    *sync;
    long         period_ns;
    struct timespec next;
    int          exit_code = 1;

    if(acquire_lock() < 0)
    {
        if(errno == EWOULDBLOCK)
        {
            fprintf(stderr, "%s: already running\n", program_name);
            return 0;
        }
        fprintf(stderr, "%s: cannot create lock: %s\n", program_name,
                strerror(errno));
        return 1;
    }

    device = msa_device_open(config->device[0] ? config->device : NULL,
                             error, sizeof(error));
    if(!device)
    {
        fprintf(stderr, "%s: %s\n", program_name, error);
        remove_pid_file();
        return 1;
    }

    capture = msa_capture_open(config->output[0] ? config->output : NULL,
                               error, sizeof(error));
    if(!capture)
    {
        fprintf(stderr, "%s: %s\n", program_name, error);
        msa_device_close(device);
        remove_pid_file();
        return 1;
    }

    renderer = msa_renderer_new(config);
    sync     = msa_sync_new(device, config);
    if(!renderer || !sync)
    {
        fprintf(stderr, "%s: out of memory\n", program_name);
        msa_renderer_free(renderer);
        msa_sync_free(sync);
        msa_capture_close(capture);
        msa_device_close(device);
        remove_pid_file();
        return 1;
    }

    if(write_pid_file() != 0)
    {
        fprintf(stderr, "%s: cannot write pid file\n", program_name);
        goto cleanup;
    }
    if(install_signal_handlers() != 0)
    {
        fprintf(stderr, "%s: cannot install signal handlers\n", program_name);
        goto cleanup;
    }

    fprintf(stderr, "%s: syncing %s\n", program_name,
            msa_capture_output_name(capture));
    fflush(stderr);

    period_ns = 1000000000L / config->fps;
    clock_gettime(CLOCK_MONOTONIC, &next);
    exit_code = 0;

    while(!stop_requested)
    {
        msa_frame frame;
        msa_rgb   colors[MSA_ZONE_COUNT];
        int       result = msa_capture_frame(capture, &frame, 1000);

        if(result < 0)
        {
            fprintf(stderr, "%s: Wayland capture failed\n", program_name);
            exit_code = 1;
            break;
        }

        if(result > 0)
        {
            if(config->y_invert)
            {
                frame.y_invert = 1;
            }
            if(msa_renderer_process(renderer, &frame, colors) >= 0)
            {
                /* A transient HID failure is retried on the next frame. */
                (void)msa_sync_apply(sync, colors);
            }
        }

        next.tv_nsec += period_ns;
        while(next.tv_nsec >= 1000000000L)
        {
            next.tv_sec++;
            next.tv_nsec -= 1000000000L;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if(now.tv_sec < next.tv_sec ||
           (now.tv_sec == next.tv_sec && now.tv_nsec < next.tv_nsec))
        {
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        }
        else
        {
            next = now; /* fell behind: resync instead of bursting */
        }
    }

cleanup:
    msa_sync_apply_restore(sync);
    msa_sync_free(sync);
    msa_renderer_free(renderer);
    msa_capture_close(capture);
    msa_device_close(device);
    remove_pid_file();
    return exit_code;
}

static int command_run(int argc, char **argv)
{
    cli_options options;
    char        error[256];
    msa_device *device;
    int         result = 1;

    if(parse_options(argc, argv, &options) != 0)
    {
        usage(stderr);
        return 2;
    }
    if(options.help)
    {
        usage(stdout);
        return 0;
    }
    if(options.version)
    {
        printf("%s %s\n", program_name, msa_version());
        return 0;
    }
    if(options.test && options.off)
    {
        fprintf(stderr, "%s: --test and --off are mutually exclusive\n",
                program_name);
        return 2;
    }

    if(!options.test && !options.off && !options.restore_only)
    {
        return run_sync(&options.config);
    }

    device = msa_device_open(options.config.device[0]
                                 ? options.config.device
                                 : NULL,
                             error, sizeof(error));
    if(!device)
    {
        fprintf(stderr, "%s: %s\n", program_name, error);
        return 1;
    }

    if(options.test)
    {
        run_test(device);
        result = 0;
    }
    else if(options.off)
    {
        result = msa_device_off(device) == 0 ? 0 : 1;
    }
    else
    {
        result = apply_restore(device, &options.config, 0);
    }

    msa_device_close(device);
    return result;
}

/* ------------------------------------------------------------------ */
/* background management                                              */
/* ------------------------------------------------------------------ */

static int has_background_incompatible_option(int argc, char **argv)
{
    int i;

    for(i = 0; i < argc; i++)
    {
        if(!strcmp(argv[i], "--test") || !strcmp(argv[i], "--off") ||
           !strcmp(argv[i], "--restore"))
        {
            return 1;
        }
    }
    return 0;
}

static int wait_until_started(pid_t pid)
{
    int i;

    for(i = 0; i < 40; i++)
    {
        int   status;
        pid_t result;

        sleep_ms(50);
        result = waitpid(pid, &status, WNOHANG);
        if(result == pid)
        {
            return -1;
        }
        if(running_pid() == pid)
        {
            return 0;
        }
    }

    return kill(pid, 0) == 0 ? 0 : -1;
}

static int command_start(int argc, char **argv)
{
    char  executable[PATH_MAX];
    char  log[512];
    char **child_argv;
    pid_t pid;
    pid_t existing;
    int   i;

    for(i = 0; i < argc; i++)
    {
        if(!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
        {
            usage(stdout);
            return 0;
        }
        if(!strcmp(argv[i], "--version"))
        {
            printf("%s %s\n", program_name, msa_version());
            return 0;
        }
    }
    if(has_background_incompatible_option(argc, argv))
    {
        fprintf(stderr,
                "%s: --test, --off and --restore cannot be started in the background\n",
                program_name);
        return 2;
    }

    existing = running_pid();
    if(existing > 0)
    {
        printf("%s: already running (pid %ld)\n", program_name,
               (long)existing);
        return 0;
    }

    if(self_path(executable, sizeof(executable)) != 0)
    {
        fprintf(stderr, "%s: cannot determine executable path\n",
                program_name);
        return 1;
    }
    log_path(log, sizeof(log));

    child_argv = calloc((size_t)argc + 3, sizeof(*child_argv));
    if(!child_argv)
    {
        fprintf(stderr, "%s: out of memory\n", program_name);
        return 1;
    }
    child_argv[0] = executable;
    child_argv[1] = "run";
    for(i = 0; i < argc; i++)
    {
        child_argv[i + 2] = argv[i];
    }
    child_argv[argc + 2] = NULL;

    pid = fork();
    if(pid < 0)
    {
        fprintf(stderr, "%s: fork failed: %s\n", program_name,
                strerror(errno));
        free(child_argv);
        return 1;
    }

    if(pid == 0)
    {
        int input;
        int output;

        setsid();

        input = open("/dev/null", O_RDONLY);
        if(input >= 0)
        {
            dup2(input, STDIN_FILENO);
            if(input > STDERR_FILENO) close(input);
        }

        output = open(log, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if(output >= 0)
        {
            dup2(output, STDOUT_FILENO);
            dup2(output, STDERR_FILENO);
            if(output > STDERR_FILENO) close(output);
        }

        execv(executable, child_argv);
        _exit(127);
    }

    free(child_argv);

    if(wait_until_started(pid) == 0)
    {
        printf("%s: started (pid %ld)\n", program_name, (long)pid);
        return 0;
    }

    fprintf(stderr, "%s: failed to start; see %s\n", program_name, log);
    return 1;
}

static int command_stop(int argc, char **argv)
{
    pid_t pid;
    int   i;

    for(i = 0; i < argc; i++)
    {
        if(!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
        {
            usage(stdout);
            return 0;
        }
    }

    pid = running_pid();
    if(pid <= 0)
    {
        printf("%s: stopped\n", program_name);
        apply_restore_fallback();
        return 0;
    }

    if(kill(pid, SIGTERM) != 0 && errno != ESRCH)
    {
        fprintf(stderr, "%s: cannot stop pid %ld: %s\n", program_name,
                (long)pid, strerror(errno));
        return 1;
    }

    for(i = 0; i < 40; i++)
    {
        if(kill(pid, 0) != 0)
        {
            break;
        }
        sleep_ms(50);
    }
    if(kill(pid, 0) == 0)
    {
        kill(pid, SIGKILL);
        sleep_ms(100);
    }

    {
        char path[512];
        runtime_path("pid", path, sizeof(path));
        unlink(path);
    }

    apply_restore_fallback();
    printf("%s: stopped\n", program_name);
    return 0;
}

static int command_restart(int argc, char **argv)
{
    int result = command_stop(0, NULL);
    if(result != 0)
    {
        return result;
    }
    return command_start(argc, argv);
}

static int command_status(int argc, char **argv)
{
    pid_t pid;
    int   i;

    for(i = 0; i < argc; i++)
    {
        if(!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
        {
            usage(stdout);
            return 0;
        }
    }

    pid = running_pid();
    if(pid > 0)
    {
        printf("running (pid %ld)\n", (long)pid);
        return 0;
    }
    printf("stopped\n");
    return 1;
}

static int command_toggle(int argc, char **argv)
{
    if(running_pid() > 0)
    {
        return command_stop(argc, argv);
    }
    return command_start(argc, argv);
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static int is_command(const char *text)
{
    return !strcmp(text, "run") || !strcmp(text, "start") ||
           !strcmp(text, "stop") || !strcmp(text, "restart") ||
           !strcmp(text, "toggle") || !strcmp(text, "status");
}

int main(int argc, char **argv)
{
    const char *base;
    const char *command;
    int         first = 1;

    base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    program_name = base;

    if(argc > 1 && is_command(argv[1]))
    {
        command = argv[1];
        first = 2;
    }
    else
    {
        command = strstr(base, "toggle") ? "toggle" : "run";
    }

    if(!strcmp(command, "start"))
    {
        return command_start(argc - first, argv + first);
    }
    if(!strcmp(command, "stop"))
    {
        return command_stop(argc - first, argv + first);
    }
    if(!strcmp(command, "restart"))
    {
        return command_restart(argc - first, argv + first);
    }
    if(!strcmp(command, "status"))
    {
        return command_status(argc - first, argv + first);
    }
    if(!strcmp(command, "toggle"))
    {
        return command_toggle(argc - first, argv + first);
    }
    return command_run(argc - first, argv + first);
}
