// Native camera-analysis tools run Haller's two inference jobs serially.
// This must execute BOTH jobs: the firmware scheduler runs them concurrently,
// but dropping the second job leaves half of each detector/reader pass undone.
void platform_parallel(void (*fn)(void *), void *a, void *b) {
    if (!fn) return;
    fn(a);
    if (b) fn(b);
}
