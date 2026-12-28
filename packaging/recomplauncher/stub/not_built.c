/* Placeholder for the built game.
 *
 * RecompLauncher checks that the program in `start.program` exists when a build
 * is added, and the game does not exist until the setup step has built it. This
 * small program sits at that path so the check passes; the build overwrites it.
 * If it is ever run - setup was skipped - say what to do instead of failing
 * silently.
 */
#include <stdio.h>

int main(void)
{
    fputs("The game has not been built yet.\n"
          "\n"
          "In RecompLauncher, run the setup step for this game. By hand:\n"
          "    ps2x_build --prepare --game <your disc image> --id " GAME_ID "\n"
          "\n"
          "It reads your own copy of the disc; nothing derived from it is shipped.\n",
          stderr);
    return 1;
}
