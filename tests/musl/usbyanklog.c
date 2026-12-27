// usbyank on a volume with a journal, which the unplugging aborts. The disk
// that comes afterwards is another one without a journal: its unmount still has
// to write everything out.
#define JOURNAL
#include "usbyank.c"
