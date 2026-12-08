#include "sidebar.h"

typedef enum {
    PWR_NONE = 0,
    PWR_OFF,
    PWR_REBOOT,
    PWR_LOGOUT
} PendingPowerAction;

struct PowerState {
    AppState *app;
    GtkWidget *confirm_box;
    GtkWidget *confirm_lbl;
    GtkWidget *yes_btn;
    GtkWidget *no_btn;
    PendingPowerAction pending_power;
};

static void show_power_confirm(PowerState *st, PendingPowerAction act,
                               const char *msg)
{
    st->pending_power = act;
    gtk_label_set_text(GTK_LABEL(st->confirm_lbl), msg);
    gtk_widget_set_visible(st->yes_btn, TRUE);
    gtk_widget_set_visible(st->no_btn, TRUE);
    gtk_widget_set_visible(st->confirm_box, TRUE);
}

static void show_power_error(PowerState *st, const char *msg) {
    st->pending_power = PWR_NONE;
    gtk_label_set_text(GTK_LABEL(st->confirm_lbl), msg);
    gtk_widget_set_visible(st->yes_btn, FALSE);
    gtk_widget_set_visible(st->no_btn, TRUE);
    gtk_widget_set_visible(st->confirm_box, TRUE);
}

static void on_pwr_off_clicked(GtkButton *b, gpointer d) {
    (void)b;
    show_power_confirm((PowerState *)d, PWR_OFF, "Confirm power off?");
}

static void on_pwr_reboot_clicked(GtkButton *b, gpointer d) {
    (void)b;
    show_power_confirm((PowerState *)d, PWR_REBOOT, "Confirm reboot?");
}

static void on_pwr_suspend_clicked(GtkButton *b, gpointer d) {
    (void)b;
    PowerState *st = (PowerState *)d;
    st->pending_power = PWR_NONE;
    gtk_widget_set_visible(st->confirm_box, FALSE);
    const char *argv[] = {"systemctl", "suspend", NULL};
    GSubprocess *proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
    if (!proc) {
        show_power_error(st, "Suspend failed");
        return;
    }
    g_object_unref(proc);
}

static void on_pwr_logout_clicked(GtkButton *b, gpointer d) {
    (void)b;
    show_power_confirm((PowerState *)d, PWR_LOGOUT, "Confirm Hyprland exit?");
}

static void on_pwr_confirm_yes(GtkButton *b, gpointer d) {
    (void)b;
    PowerState *st = (PowerState *)d;
    PendingPowerAction act = st->pending_power;
    st->pending_power = PWR_NONE;
    gtk_widget_set_visible(st->confirm_box, FALSE);

    const char *argv_off[] = {"systemctl", "poweroff", NULL};
    const char *argv_reb[] = {"systemctl", "reboot", NULL};
    const char *argv_out[] = {"hyprctl", "dispatch", "exit", NULL};

    const char *const *target = NULL;
    if (act == PWR_OFF) {
        target = argv_off;
    } else if (act == PWR_REBOOT) {
        target = argv_reb;
    } else if (act == PWR_LOGOUT) {
        target = argv_out;
    }

    if (target) {
        GSubprocess *proc = g_subprocess_newv(target, G_SUBPROCESS_FLAGS_NONE, NULL);
        if (!proc) {
            show_power_error(st, "Command failed");
            return;
        }
        g_object_unref(proc);
    }
}

static void on_pwr_confirm_no(GtkButton *b, gpointer d) {
    (void)b;
    PowerState *st = (PowerState *)d;
    st->pending_power = PWR_NONE;
    gtk_widget_set_visible(st->confirm_box, FALSE);
}

PowerState *power_module_create(AppState *app, GtkBox *container) {
    PowerState *st = g_new0(PowerState, 1);
    st->app = app;

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(card, "tui-card");
    gtk_widget_add_css_class(card, "tui-sec-pwr");

    GtkWidget *pwr_title = gtk_label_new("[ POWER ]");
    gtk_widget_add_css_class(pwr_title, "tui-card-title");
    gtk_label_set_xalign(GTK_LABEL(pwr_title), 0.0f);
    gtk_box_append(GTK_BOX(card), pwr_title);

    GtkWidget *pwr_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *btn_off = gtk_button_new_with_label("󰐥 OFF");
    GtkWidget *btn_reb = gtk_button_new_with_label("󰜉 REBOOT");
    GtkWidget *btn_sus = gtk_button_new_with_label(" SUSPEND");
    GtkWidget *btn_out = gtk_button_new_with_label("󰍃 LOGOUT");

    GtkWidget *pbtns[] = {btn_off, btn_reb, btn_sus, btn_out};
    for (int i = 0; i < 4; i++) {
        gtk_widget_add_css_class(pbtns[i], "tui-btn");
        gtk_widget_set_hexpand(pbtns[i], TRUE);
        gtk_box_append(GTK_BOX(pwr_row), pbtns[i]);
    }
    gtk_widget_add_css_class(btn_off, "tui-btn-danger");
    gtk_widget_add_css_class(btn_reb, "tui-btn-warn");
    gtk_widget_add_css_class(btn_sus, "tui-btn-accent");
    gtk_widget_add_css_class(btn_out, "tui-btn-warn");

    g_signal_connect(btn_off, "clicked", G_CALLBACK(on_pwr_off_clicked), st);
    g_signal_connect(btn_reb, "clicked", G_CALLBACK(on_pwr_reboot_clicked), st);
    g_signal_connect(btn_sus, "clicked", G_CALLBACK(on_pwr_suspend_clicked), st);
    g_signal_connect(btn_out, "clicked", G_CALLBACK(on_pwr_logout_clicked), st);

    gtk_box_append(GTK_BOX(card), pwr_row);

    st->confirm_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(st->confirm_box, "tui-subbox");
    st->confirm_lbl = gtk_label_new("Confirm?");
    gtk_widget_add_css_class(st->confirm_lbl, "tui-err");
    gtk_widget_set_hexpand(st->confirm_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(st->confirm_lbl), 0.0f);
    GtkWidget *yes_btn = gtk_button_new_with_label("[YES]");
    GtkWidget *no_btn = gtk_button_new_with_label("[NO]");
    st->yes_btn = yes_btn;
    st->no_btn = no_btn;
    gtk_widget_add_css_class(yes_btn, "tui-btn");
    gtk_widget_add_css_class(yes_btn, "tui-btn-danger");
    gtk_widget_add_css_class(no_btn, "tui-btn");
    g_signal_connect(yes_btn, "clicked", G_CALLBACK(on_pwr_confirm_yes), st);
    g_signal_connect(no_btn, "clicked", G_CALLBACK(on_pwr_confirm_no), st);

    gtk_box_append(GTK_BOX(st->confirm_box), st->confirm_lbl);
    gtk_box_append(GTK_BOX(st->confirm_box), yes_btn);
    gtk_box_append(GTK_BOX(st->confirm_box), no_btn);
    gtk_widget_set_visible(st->confirm_box, FALSE);
    gtk_box_append(GTK_BOX(card), st->confirm_box);

    gtk_box_append(container, card);
    return st;
}

void power_module_destroy(PowerState *st) {
    g_free(st);
}
