// A small program that starts another one beside itself and then waits for it: Slay the Spire's launcher and its Java
// (issue 275). There is no second process on a phone, so the other one takes this one's place at the wait. The bench stands
// in for the runner: it takes the program named "the_game" and looks at what it was handed.
#include "bench.h"
extern char** environ;
int posix_spawn(int* pid, const char* path, void* const* actions, void* const* attr, char* const* argv, char* const* envp);
int posix_spawn_file_actions_init(void** actions);
int posix_spawn_file_actions_adddup2(void** actions, int from, int to);
int posix_spawn_file_actions_destroy(void** actions);
int waitpid(int pid, int* status, int options);
int pipe(int*);
int close(int);
int chdir(const char*);
int fork(void);
int execv(const char* path, char* const* argv);
int execve(const char* path, char* const* argv, char* const* envp);
int posix_spawnp(int* pid, const char* name, void* const* actions, void* const* attr, char* const* argv, char* const* envp);
void _exit(int);
void bench_take_the_game(void);  // from now on "the_game" can be started; it reports and ends with this program's result

int main(void)
{
    char* game[] = {"the_game", "-jar", "desktop.jar", NULL};
    char* env[] = {"HELPER=yes", "PATH=/usr/bin", NULL};
    int pid = 77, status = 0, ends[2] = {-1, -1};
    check(posix_spawn(&pid, "/tmp/the_game", NULL, NULL, game, env) != 0, "a program nobody can start is an error");
    bench_take_the_game();
    check(posix_spawn(&pid, "/tmp/something_else", NULL, NULL, game, env) == 8, "not a program that can run here: ENOEXEC");

    void* actions = NULL;
    check(pipe(ends) == 0, "a pipe");
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    check(posix_spawn(&pid, "/tmp/the_game", &actions, NULL, game, env) == 8, "one that would write to this one cannot wait for its end");
    posix_spawn_file_actions_destroy(&actions);
    close(ends[0]);
    close(ends[1]);

    // the child's part of a fork that fails to start its program
    int child = fork();
    if (child == 0) {
        execv("/tmp/something_else", game);
        _exit(127);
    }
    check(child == -1 || waitpid(child, &status, 0) == child, "fork and a program that cannot run here");

    char* asks[] = {"lsb_release", "-a", NULL};
    check(posix_spawnp(&pid, "lsb_release", NULL, NULL, asks, env) == 2, "a tool of Linux is not there: ENOENT");

#if __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ >= 140000
    pid = fork();  // the other way to say the same: the child goes to its folder and becomes the game
    if (pid == 0) {
        chdir("/tmp");
        execve("./the_game", game, env);
        _exit(127);
    }
    check(pid > 1, "the game is started by fork and exec");
#else
    check(chdir("/tmp") == 0, "chdir");
    check(posix_spawn(&pid, "the_game", NULL, NULL, game, env) == 0 && pid > 1, "the game is started");
#endif
    int second = 0;
    check(posix_spawn(&second, "/tmp/the_game", NULL, NULL, game, env) == 8, "a second one beside it is not");
    check(waitpid(pid, &status, 1) == 0, "it still runs, says a look without waiting");
    check(chdir("/") == 0, "chdir");
    if (g_failed) exit(finish());
    waitpid(pid, &status, 0);
    check(0, "the wait goes over to the game");
    return finish();
}
