/* Entry point for the standalone `glowlang` CLI executable.
   Kept separate from the runtime library so host programs can link
   libglowlang without symbol conflicts on main(). */
#include "glowlang.h"

int main(int argc, char **argv) {
    return glow_main(argc, argv);
}
