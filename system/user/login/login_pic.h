/* login_pic.h -- the account's round picture: DeviOS's own ones, or a picture file */
#ifndef LOGIN_PIC_H
#define LOGIN_PIC_H
#include <stdint.h>
#define KABS(a) ((a) < 0 ? -(a) : (a))
extern const char *const login_pic_ids[], *const login_pic_names[];     /* "horizon", "Horizon"; 0 at the end */
/* s x s pixels, 0xAARRGGBB straight alpha, a disc; picture: an id or a path; name: for its first letter */
void login_pic_render(uint32_t *px, int s, const char *picture, const char *name);
#endif
