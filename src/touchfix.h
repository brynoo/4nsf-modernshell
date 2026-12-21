/* touchfix - the panel's x reading at times falls back to a coarse grid (device log 2026-12-16: nearly every tap
 * at x = 4, 82, 160, 239, 318, 396 or 475, y stays exact). The cause is below us, in the panel or its converter.
 * Here: notice it, and say how sure x is, so that ui.c can pick the button that was most likely meant.
 * Plain C, tested by test/touchfix_test.c. */
#ifndef TOUCHFIX_H
#define TOUCHFIX_H

#define TOUCHFIX_REACH 42               /* a coarse x may be this far from the finger */

int  touchfix_down(int x);              /* every new touch; 1 = x is coarse at the moment */
void touchfix_move(int x);              /* further samples of the same touch */
int  touchfix_coarse(void);
int  touchfix_mean(void);               /* average of the samples of this touch: between two grid points it is better than either */
void touchfix_reset(void);

/* how well a button [bx, bx + bw) fits a coarse x: smaller is better, < 0 = out of reach */
int  touchfix_score(int x, int bx, int bw);
#endif
