#define N2T_CONNECT_TEST
#include "../plugins/connect/main.c"
#include <assert.h>

int main(void)
{
    n2t_draw_builder draw;
    n2t_ui popup;
    assert(!n2t_draw_builder_init(&draw));
    n2t_ui_init(&popup, NULL, 6, 10);
    n2t_ui_begin(&popup, &draw, COLS * 6, dialog_height(CONFIRM, 10));
    const char *page = "Continue?\n\n\n\n\n\n\n\n";
    assert(n2t_ui_confirm_modal(&popup, "SSH confirmation", page, false) == N2T_CONFIRM_NONE);
    assert(!n2t_ui_end(&popup) && popup.modal);
    n2t_draw_builder_free(&draw);
    return 0;
}
