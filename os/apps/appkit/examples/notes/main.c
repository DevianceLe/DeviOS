/* Notes: a field and a list that is there again at the next start.  The window can be resized. */
#include "app.h"

enum { FIELD = 1, ADD, DELETE, LIST };

static ui_widget *list, *field, *delete_button;

static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_COMMAND && ev->command.id == ADD) {          /* also Enter in the field: it is the main button */
        char text[256];
        ui_widget_text(field, text, sizeof text);
        if (text[0]) ui_list_add(list, text, 0);
        ui_widget_set_text(field, "");
        ui_widget_focus(field);
    } else if (ev->type == UI_EV_COMMAND && ev->command.id == DELETE) {
        ui_list_remove(list, ui_list_selected(list));
    } else if (ev->type != UI_EV_CHANGED) {
        return 0;
    }
    ui_widget_enable(delete_button, ui_list_selected(list) >= 0);
    return 1;
}

int main(void)
{
    ui_window *w = app_window(420, 400, UI_WIN_RESIZABLE, on_event);
    field = ui_textfield(w, 16, 16, 292, 34, "", FIELD);
    ui_widget_set_anchor(field, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_RIGHT);
    ui_widget *add = ui_button(w, 318, 16, 86, 34, "Add", ADD);
    ui_widget_set_anchor(add, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_button_set_style(add, UI_BUTTON_DEFAULT);
    list = ui_list(w, 16, 62, 388, 276, LIST);
    ui_widget_set_anchor(list, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    app_keep_list(list, "notes.txt");                                  /* the notes of the last time; and every change is kept */
    delete_button = ui_button(w, 16, 350, 110, 34, "Delete", DELETE);
    ui_widget_set_anchor(delete_button, UI_ANCHOR_LEFT | UI_ANCHOR_BOTTOM);
    ui_widget_enable(delete_button, 0);
    ui_widget_focus(field);
    return ui_run();
}
