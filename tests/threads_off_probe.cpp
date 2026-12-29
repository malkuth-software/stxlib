// The negative control of stxlib_web_threads_off (tools/
// check_web_threads_off.py): a program of the web built without threads
// that is compiled and linked with -pthread on purpose, as a target that
// took it through Threads::Threads or its own options would be. Its link
// line and its module's shared memory must both be caught.

int main() { return 0; }
