// Included by helpers/panels.c. Bluetooth devices (› next to Bluetooth in the control center, or a right
// click on the bar's Bluetooth icon). Click a new device to add it (pair, trust, connect), a saved one to connect.
// Right click on a device: Connect / Disconnect · Trust · Remove, or Add, inline under its name.
// R searches for devices, B switches Bluetooth on/off.
// BlueZ over D-Bus, all asynchronous (bluetoothctl hangs when bluetoothd isn't running). While adding a
// device we are its pairing agent: codes are confirmed or typed in the popup.
#define BZ "org.bluez"
#define BZ_AGENT "/dev/hyprminimal/BluetoothAgent"
#define BT_SCAN_S 30

typedef struct { char *path, *name, *icon; gboolean paired, connected, trusted; int battery; } BDev;
enum { BOP_ADD, BOP_CONNECT, BOP_DISCONNECT, BOP_TRUST, BOP_UNTRUST, BOP_REMOVE };

static struct {
    GtkWidget *scan, *sw, *status, *list, *ask, *ask_lbl, *ask_entry, *ask_ok;
    GDBusConnection *bus;
    guint subs[3], later, scan_end, agent_id;
    gboolean open, sync, loading, again, busy, scanning, powered;
    char *adapter;               // object path, NULL: none
    char *shown;                 // what the list was built from: it is rebuilt only when this changes
    char *open_path;             // the device whose right-click options are open (kept across reloads)
    int op;                      // the running operation, on op_path
    char *op_path, *op_name;
    GDBusMethodInvocation *asking;   // BlueZ waits for an answer from the user
} BT;

static void bdev_free(gpointer d) {
    BDev *b = d;
    g_free(b->path); g_free(b->name); g_free(b->icon);
    g_free(b);
}

static void bt_status(const char *text) {
    gtk_label_set_label(GTK_LABEL(BT.status), text ? text : "");
    gtk_widget_set_visible(BT.status, text && *text);
}

static void bt_statusf(const char *fmt, const char *arg) {
    char **p = g_strsplit(fmt, "%s", 2), *s = g_strjoinv(arg, p);
    bt_status(s);
    g_free(s);
    g_strfreev(p);
}

static void bt_call(const char *path, const char *iface, const char *method, GVariant *args, int timeout_ms,
                    GAsyncReadyCallback cb) {
    g_dbus_connection_call(BT.bus, BZ, path, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, timeout_ms,
                           NULL, cb, NULL);
}

static void bt_set(const char *path, const char *iface, const char *prop, gboolean v, GAsyncReadyCallback cb) {
    bt_call(path, "org.freedesktop.DBus.Properties", "Set",
            g_variant_new("(ssv)", iface, prop, g_variant_new_boolean(v)), 10000, cb);
}

// finish a call: NULL when it worked, else what went wrong (free it)
static char *bt_finish(GAsyncResult *res) {
    GError *e = NULL;
    GVariant *v = g_dbus_connection_call_finish(BT.bus, res, &e);
    if (v) { g_variant_unref(v); return NULL; }
    char *name = g_dbus_error_get_remote_error(e), *s;
    g_dbus_error_strip_remote_error(e);
    const char *m = e->message;
    if (strstr(m, "page-timeout") || strstr(m, "Host is down") || strstr(m, "abort-by-local"))
        s = g_strdup("no answer, is it on and in range?");
    else if (strstr(m, "profile-unavailable")) s = g_strdup("nothing here can use this device");
    else if (name && strstr(name, ".Authentication")) s = g_strdup("pairing was refused, cancelled or timed out");
    else if (name && strstr(name, ".Blocked")) s = g_strdup("it is blocked (airplane mode or rfkill)");
    else if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) || (name && strstr(name, ".NoReply")))
        s = g_strdup("it took too long");
    else s = g_strndup(m, 120);
    g_free(name);
    g_error_free(e);
    return s;
}

// ---- the list
static void bt_op(BDev *d, int op);
static void bt_load(void);

static gboolean bt_load_later(gpointer d) { (void)d; BT.later = 0; bt_load(); return G_SOURCE_REMOVE; }

static void bt_changed(void) {   // BlueZ signals come in bursts, mostly signal strength
    if (BT.open && !BT.later) BT.later = g_timeout_add(300, bt_load_later, NULL);
}

static void bt_options_show(GtkWidget *row, gboolean show) {
    GtkWidget *acts = g_object_get_data(G_OBJECT(row), "acts"), *rm = g_object_get_data(G_OBJECT(row), "remove");
    gtk_widget_set_visible(acts, show);
    if (!show && rm) {
        gtk_button_set_label(GTK_BUTTON(rm), "Remove");
        gtk_widget_remove_css_class(rm, "danger");
    }
}

static void on_bt_menu(GtkGestureClick *g, int n_press, double x, double y, gpointer row) {
    (void)n_press; (void)x; (void)y;
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
    BDev *d = g_object_get_data(G_OBJECT(row), "dev");
    gboolean show = !gtk_widget_get_visible(g_object_get_data(G_OBJECT(row), "acts"));
    for (GtkWidget *r = gtk_widget_get_first_child(BT.list); r; r = gtk_widget_get_next_sibling(r))
        if (r != row) bt_options_show(r, FALSE);   // one open at a time
    bt_options_show(row, show);
    g_free(BT.open_path);
    BT.open_path = show ? g_strdup(d->path) : NULL;
}

static void on_bt_opt(GtkButton *b, gpointer row) {
    int op = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "op"));
    if (op == BOP_REMOVE && !gtk_widget_has_css_class(GTK_WIDGET(b), "danger")) {   // first click asks
        gtk_button_set_label(b, "Remove? Click again");
        gtk_widget_add_css_class(GTK_WIDGET(b), "danger");
        return;
    }
    bt_op(g_object_get_data(G_OBJECT(row), "dev"), op);
}

static GtkWidget *bt_opt_btn(GtkWidget *box, const char *label, int op, GtkWidget *row, const char *tip) {
    GtkWidget *b = wifi_opt_btn(box, label, G_CALLBACK(on_bt_opt), row);
    g_object_set_data(G_OBJECT(b), "op", GINT_TO_POINTER(op));
    gtk_widget_set_tooltip_text(b, tip);
    return b;
}

static const char *bt_glyph(const char *icon) {   // BlueZ's icon name for the kind of device
    if (!icon) return "\U000f00af";
    if (g_str_has_prefix(icon, "audio")) return "\U000f02cb";
    if (g_str_has_prefix(icon, "phone")) return "\U000f011c";
    if (g_str_has_prefix(icon, "input-keyboard")) return "\U000f030c";
    if (g_str_has_prefix(icon, "input-mouse")) return "\U000f037d";
    if (g_str_has_prefix(icon, "input-gaming")) return "\U000f0297";
    if (g_str_has_prefix(icon, "computer")) return "\U000f0322";
    return "\U000f00af";
}

static GtkWidget *bt_row(BDev *d) {   // takes d
    GtkWidget *row = gtk_list_box_row_new(), *col = VBOX(0, NULL), *top = HBOX(12, NULL);
    g_object_set_data_full(G_OBJECT(row), "dev", d, bdev_free);
    gtk_widget_set_cursor_from_name(row, "pointer");
    GtkWidget *g = lbl(bt_glyph(d->icon), "sig", 0), *name = lbl(d->name, "net-name", 0);
    gtk_widget_set_valign(g, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(name, TRUE);
    gtk_box_append(GTK_BOX(top), g);
    gtk_box_append(GTK_BOX(top), name);
    char *tag = d->connected && d->battery >= 0 ? g_strdup_printf("Connected · %d%%", d->battery)
                                                : g_strdup(d->connected ? "Connected" : d->paired ? "Saved" : "New");
    GtkWidget *tl = lbl(tag, "muted caption", 0);
    g_free(tag);
    gtk_widget_set_valign(tl, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(top), tl);
    gtk_box_append(GTK_BOX(col), top);
    GtkWidget *acts = HBOX(6, "wifi-opts");
    if (d->paired || d->connected) {
        bt_opt_btn(acts, d->connected ? "Disconnect" : "Connect", d->connected ? BOP_DISCONNECT : BOP_CONNECT, row, NULL);
        bt_opt_btn(acts, d->trusted ? "Untrust" : "Trust", d->trusted ? BOP_UNTRUST : BOP_TRUST, row,
                   "A trusted device may reconnect by itself");
        g_object_set_data(G_OBJECT(row), "remove", bt_opt_btn(acts, "Remove", BOP_REMOVE, row, NULL));
    } else bt_opt_btn(acts, "Add device", BOP_ADD, row, "Pair, trust and connect");
    gtk_box_append(GTK_BOX(col), acts);
    g_object_set_data(G_OBJECT(row), "acts", acts);
    gtk_widget_set_visible(acts, !g_strcmp0(BT.open_path, d->path));
    GtkGesture *rc = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rc), GDK_BUTTON_SECONDARY);
    g_signal_connect(rc, "pressed", G_CALLBACK(on_bt_menu), row);
    gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(rc));
    gtk_widget_set_tooltip_text(row, "Right-click for options");
    if (d->connected) gtk_widget_add_css_class(row, "on");
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), col);
    return row;
}

static gint bdev_cmp(gconstpointer a, gconstpointer b) {
    const BDev *x = *(BDev *const *)a, *y = *(BDev *const *)b;
    if (x->connected != y->connected) return x->connected ? -1 : 1;
    if (x->paired != y->paired) return x->paired ? -1 : 1;
    int c = g_utf8_collate(x->name, y->name);
    return c ? c : strcmp(x->path, y->path);
}

static void bt_scan_button(void) {
    gtk_widget_set_sensitive(BT.scan, BT.powered && !BT.scanning && !BT.busy);
    gtk_button_set_label(GTK_BUTTON(BT.scan), BT.scanning ? "• • •" : "\U000f0450");
    gtk_widget_set_tooltip_text(BT.scan, BT.scanning ? "Searching…" : "Search for devices (R)");
}

static void bt_show(GVariant *objs) {   // a{oa{sa{sv}}}, NULL: no BlueZ
    GPtrArray *devs = g_ptr_array_new();
    GVariantIter it;
    const char *path;
    GVariant *ifs;
    g_clear_pointer(&BT.adapter, g_free);
    BT.powered = FALSE;
    if (objs) {   // the first adapter (hci0)
        g_variant_iter_init(&it, objs);
        while (g_variant_iter_loop(&it, "{&o@a{sa{sv}}}", &path, &ifs)) {
            GVariant *a = g_variant_lookup_value(ifs, "org.bluez.Adapter1", G_VARIANT_TYPE_VARDICT);
            if (a && (!BT.adapter || strcmp(path, BT.adapter) < 0)) {
                g_free(BT.adapter);
                BT.adapter = g_strdup(path);
                BT.powered = FALSE;
                g_variant_lookup(a, "Powered", "b", &BT.powered);
            }
            if (a) g_variant_unref(a);
        }
    }
    if (BT.powered) {
        g_variant_iter_init(&it, objs);
        while (g_variant_iter_loop(&it, "{&o@a{sa{sv}}}", &path, &ifs)) {
            GVariant *v = g_variant_lookup_value(ifs, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
            if (!v) continue;
            const char *adapter = "", *alias = NULL, *name = NULL;
            BDev *d = g_new0(BDev, 1);
            g_variant_lookup(v, "Adapter", "&o", &adapter);
            g_variant_lookup(v, "Alias", "&s", &alias);
            g_variant_lookup(v, "Name", "&s", &name);
            g_variant_lookup(v, "Icon", "s", &d->icon);
            g_variant_lookup(v, "Paired", "b", &d->paired);
            g_variant_lookup(v, "Connected", "b", &d->connected);
            g_variant_lookup(v, "Trusted", "b", &d->trusted);
            d->path = g_strdup(path);
            d->name = g_strdup(alias && *alias ? alias : name ? name : "Unknown device");
            d->battery = -1;
            GVariant *bat = g_variant_lookup_value(ifs, "org.bluez.Battery1", G_VARIANT_TYPE_VARDICT);
            guchar pc;
            if (bat && g_variant_lookup(bat, "Percentage", "y", &pc)) d->battery = pc;
            if (bat) g_variant_unref(bat);
            // nearby things that don't say their name (beacons, …) would only be a list of addresses
            if (!strcmp(adapter, BT.adapter) && (name || d->paired || d->connected)) g_ptr_array_add(devs, d);
            else bdev_free(d);
            g_variant_unref(v);
        }
    }
    g_ptr_array_sort(devs, bdev_cmp);
    BT.sync = TRUE;
    gtk_switch_set_active(GTK_SWITCH(BT.sw), BT.powered);
    BT.sync = FALSE;
    gtk_widget_set_sensitive(BT.sw, BT.adapter != NULL);
    if (!BT.powered) BT.scanning = FALSE;
    bt_scan_button();
    GString *sig = g_string_new(BT.adapter ? BT.powered ? "on" : "off" : objs ? "none" : "no service");
    if (BT.scanning) g_string_append(sig, " scanning");
    guint head = sig->len;
    for (guint i = 0; i < devs->len; i++) {
        BDev *d = g_ptr_array_index(devs, i);
        g_string_append_printf(sig, "\n%s %s %s %d%d%d %d", d->path, d->name, d->icon ? d->icon : "", d->paired,
                               d->connected, d->trusted, d->battery);
    }
    // the header line or an empty list changed: say so. A result ("Removed …") stays until then
    gboolean same_head = BT.shown && !strncmp(BT.shown, sig->str, head) && (!BT.shown[head] || BT.shown[head] == '\n');
    gboolean was_empty = !BT.shown || !strchr(BT.shown, '\n');
    if (!BT.busy && (!same_head || was_empty != !devs->len)) {
        gboolean hw = g_file_test("/sys/class/bluetooth", G_FILE_TEST_IS_DIR);
        bt_status(!objs && hw ? "The Bluetooth service isn't running (bluetooth.service)." :
                  !BT.adapter ? "No Bluetooth adapter found" : !BT.powered ? "Bluetooth is off" :
                  BT.scanning ? "Searching… put the new device in pairing mode" :
                  devs->len ? NULL : "No devices. Press R to search.");
    }
    if (g_strcmp0(BT.shown, sig->str) != 0) {   // unchanged rows stay, so a click never lands on a new list
        gtk_list_box_remove_all(GTK_LIST_BOX(BT.list));
        for (guint i = 0; i < devs->len; i++)
            gtk_list_box_append(GTK_LIST_BOX(BT.list), bt_row(g_ptr_array_index(devs, i)));
        gtk_widget_set_visible(BT.list, devs->len > 0);
    } else for (guint i = 0; i < devs->len; i++) bdev_free(g_ptr_array_index(devs, i));
    g_ptr_array_unref(devs);
    g_free(BT.shown);
    BT.shown = g_string_free(sig, FALSE);
}

static void bt_loaded(GObject *src, GAsyncResult *res, gpointer d) {
    (void)d;
    GVariant *v = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, NULL);
    BT.loading = FALSE;
    if (BT.open) {
        GVariant *objs = v ? g_variant_get_child_value(v, 0) : NULL;
        bt_show(objs);
        if (objs) g_variant_unref(objs);
        if (BT.again) bt_load();
    }
    if (v) g_variant_unref(v);
}

static void bt_load(void) {
    if (!BT.bus) { bt_show(NULL); return; }
    BT.again = BT.loading;       // something changed while a reply is on its way: once more after it
    if (BT.loading) return;
    BT.loading = TRUE;
    g_dbus_connection_call(BT.bus, BZ, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
                           G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL,
                           bt_loaded, NULL);
}

static void bt_signal(GDBusConnection *c, const char *s, const char *o, const char *i, const char *n, GVariant *v,
                      gpointer d) {
    (void)c; (void)s; (void)o; (void)i; (void)n; (void)v; (void)d;
    bt_changed();
}

// ---- search
static void bt_scan_stop(void) {
    if (BT.scan_end) { g_source_remove(BT.scan_end); BT.scan_end = 0; }
    if (BT.scanning && BT.adapter) bt_call(BT.adapter, "org.bluez.Adapter1", "StopDiscovery", NULL, 5000, NULL);
    BT.scanning = FALSE;
}

static gboolean bt_scan_over(gpointer d) {
    (void)d;
    BT.scan_end = 0;
    bt_scan_stop();
    bt_load();
    return G_SOURCE_REMOVE;
}

static void bt_scan_started(GObject *src, GAsyncResult *res, gpointer d) {
    (void)src; (void)d;
    char *err = bt_finish(res);
    if (err && BT.open && BT.scanning) {
        bt_scan_stop();
        bt_scan_button();
        bt_statusf("Couldn't search: %s", err);
    }
    g_free(err);
}

static void bt_scan(void) {
    if (!BT.adapter || !BT.powered || BT.scanning || BT.busy) return;
    BT.scanning = TRUE;
    BT.scan_end = g_timeout_add_seconds(BT_SCAN_S, bt_scan_over, NULL);
    bt_call(BT.adapter, "org.bluez.Adapter1", "StartDiscovery", NULL, 10000, bt_scan_started);
    bt_load();
}

// ---- pairing agent: only answers for the device being added
static void bt_ask_end(gboolean yes) {
    GDBusMethodInvocation *inv = BT.asking;
    BT.asking = NULL;
    if (inv) {
        const char *m = g_dbus_method_invocation_get_method_name(inv), *t = gtk_editable_get_text(GTK_EDITABLE(BT.ask_entry));
        if (!yes) g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.Rejected", "Rejected");
        else if (!strcmp(m, "RequestPinCode")) g_dbus_method_invocation_return_value(inv, g_variant_new("(s)", t));
        else if (!strcmp(m, "RequestPasskey"))
            g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", (guint32)strtoul(t, NULL, 10)));
        else g_dbus_method_invocation_return_value(inv, NULL);
    }
    gtk_editable_set_text(GTK_EDITABLE(BT.ask_entry), "");
    gtk_widget_set_visible(BT.ask, FALSE);
}

static void on_bt_ask(GtkWidget *w, gpointer yes) {
    (void)w;
    if (yes && BT.asking && gtk_widget_get_visible(BT.ask_entry)) {
        const char *t = gtk_editable_get_text(GTK_EDITABLE(BT.ask_entry));
        gboolean num = !strcmp(g_dbus_method_invocation_get_method_name(BT.asking), "RequestPasskey");
        size_t len = strlen(t);
        if (!len || len > (num ? 6 : 16) || (num && strspn(t, "0123456789") != len)) {
            bt_status(num ? "The code is up to 6 digits." : "The code is 1 to 16 characters.");
            return;
        }
    }
    bt_ask_end(yes != NULL);
}

static void bt_ask(GDBusMethodInvocation *inv, const char *text, gboolean entry) {   // inv NULL: only shown
    bt_ask_end(FALSE);
    BT.asking = inv;
    gtk_label_set_label(GTK_LABEL(BT.ask_lbl), text);
    gtk_widget_set_visible(BT.ask_entry, entry);
    gtk_widget_set_visible(gtk_widget_get_parent(BT.ask_ok), inv != NULL);
    gtk_widget_set_visible(BT.ask, TRUE);
    if (inv) gtk_widget_grab_focus(entry ? BT.ask_entry : BT.ask_ok);
}

static void bt_agent_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *m,
                          GVariant *args, GDBusMethodInvocation *inv, gpointer d) {
    (void)c; (void)sender; (void)path; (void)iface; (void)d;
    if (!strcmp(m, "Release") || !strcmp(m, "Cancel")) {
        bt_ask_end(FALSE);
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    const char *dev;
    g_variant_get_child(args, 0, "&o", &dev);
    if (!BT.open || !BT.busy || BT.op != BOP_ADD || g_strcmp0(dev, BT.op_path) != 0) {
        g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.Rejected", "Not adding this device");
        return;
    }
    char *s = NULL;
    guint32 key = 0;
    if (!strcmp(m, "RequestConfirmation")) {
        g_variant_get_child(args, 1, "u", &key);
        s = g_strdup_printf("Does %s show the code %06u?", BT.op_name, key);
        bt_ask(inv, s, FALSE);
    } else if (!strcmp(m, "RequestPinCode") || !strcmp(m, "RequestPasskey")) {
        s = g_strdup_printf("Enter the code for %s (often 0000 or 1234)", BT.op_name);
        bt_ask(inv, s, TRUE);
    } else if (!strcmp(m, "DisplayPinCode") || !strcmp(m, "DisplayPasskey")) {
        const char *pin = NULL;
        if (!strcmp(m, "DisplayPinCode")) g_variant_get_child(args, 1, "&s", &pin);
        else g_variant_get_child(args, 1, "u", &key);
        s = pin ? g_strdup_printf("Type %s on %s, then Enter", pin, BT.op_name)
                : g_strdup_printf("Type %06u on %s, then Enter", key, BT.op_name);
        bt_ask(NULL, s, FALSE);
        g_dbus_method_invocation_return_value(inv, NULL);
    } else g_dbus_method_invocation_return_value(inv, NULL);   // RequestAuthorization, AuthorizeService: it was asked for
    g_free(s);
}

static void bt_agent_export(void) {
    static const char xml[] =
        "<node><interface name='org.bluez.Agent1'><method name='Release'/><method name='Cancel'/>"
        "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
        "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
        "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
        "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/>"
        "<arg type='q' direction='in'/></method>"
        "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
        "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
        "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
        "</interface></node>";
    static const GDBusInterfaceVTable vt = {.method_call = bt_agent_call};
    GDBusNodeInfo *ni = g_dbus_node_info_new_for_xml(xml, NULL);
    BT.agent_id = g_dbus_connection_register_object(BT.bus, BZ_AGENT, ni->interfaces[0], &vt, NULL, NULL, NULL);
    g_dbus_node_info_unref(ni);
}

// ---- operations, one at a time. Adding: register the agent, Pair, trust, Connect
static void bt_op_end(const char *fmt, const char *arg) {
    if (BT.op == BOP_ADD) {   // agent only while adding: afterwards the usual one (blueman-applet) is asked
        bt_call("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", g_variant_new("(o)", BZ_AGENT), 5000, NULL);
        bt_ask_end(FALSE);
    }
    BT.busy = FALSE;
    if (!BT.open) return;
    bt_statusf(fmt, arg);
    bt_scan_button();
    bt_load();
}

static void bt_op_done(GObject *src, GAsyncResult *res, gpointer d) {
    (void)src; (void)d;
    static const char *done[] = {"Added %s", "Connected to %s", "Disconnected from %s", "%s may reconnect by itself",
                                 "%s no longer reconnects by itself", "Removed %s"};
    static const char *fail[] = {"Added, but couldn't connect: %s", "Couldn't connect: %s", "Couldn't disconnect: %s",
                                 "Couldn't change it: %s", "Couldn't change it: %s", "Couldn't remove it: %s"};
    char *err = bt_finish(res);
    if (!err && BT.op == BOP_REMOVE) g_clear_pointer(&BT.open_path, g_free);
    bt_op_end(err ? fail[BT.op] : done[BT.op], err ? err : BT.op_name);
    g_free(err);
}

static void bt_paired(GObject *src, GAsyncResult *res, gpointer d) {
    (void)src; (void)d;
    char *err = bt_finish(res);
    if (err) {
        bt_call(BT.op_path, "org.bluez.Device1", "CancelPairing", NULL, 5000, NULL);   // when it was our timeout
        bt_op_end("Couldn't add it: %s", err);
        g_free(err);
        return;
    }
    bt_ask_end(FALSE);
    bt_set(BT.op_path, "org.bluez.Device1", "Trusted", TRUE, NULL);
    bt_call(BT.op_path, "org.bluez.Device1", "Connect", NULL, 40000, bt_op_done);
}

static void bt_agent_ready(GObject *src, GAsyncResult *res, gpointer d) {
    (void)src; (void)d;
    g_free(bt_finish(res));   // without an agent, devices that need no code still pair
    bt_call(BT.op_path, "org.bluez.Device1", "Pair", NULL, 90000, bt_paired);
}

static void bt_op(BDev *d, int op) {
    if (BT.busy || !BT.adapter) return;
    static const char *doing[] = {"Adding %s…", "Connecting to %s…", "Disconnecting from %s…", "Saving %s…", "Saving %s…",
                                  "Removing %s…"};
    BT.busy = TRUE;
    BT.op = op;
    g_free(BT.op_path); g_free(BT.op_name);
    BT.op_path = g_strdup(d->path);
    BT.op_name = g_strdup(d->name);
    if (op == BOP_ADD || op == BOP_CONNECT) bt_scan_stop();   // searching slows both down
    bt_scan_button();
    bt_statusf(doing[op], BT.op_name);
    bt_load();                   // the stopped search is noted now, so it can't replace the result later
    switch (op) {
    case BOP_ADD:
        bt_call("/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
                g_variant_new("(os)", BZ_AGENT, "KeyboardDisplay"), 5000, bt_agent_ready);
        break;
    case BOP_CONNECT: bt_call(BT.op_path, "org.bluez.Device1", "Connect", NULL, 40000, bt_op_done); break;
    case BOP_DISCONNECT: bt_call(BT.op_path, "org.bluez.Device1", "Disconnect", NULL, 15000, bt_op_done); break;
    case BOP_REMOVE:
        bt_call(BT.adapter, "org.bluez.Adapter1", "RemoveDevice", g_variant_new("(o)", BT.op_path), 15000, bt_op_done);
        break;
    default: bt_set(BT.op_path, "org.bluez.Device1", "Trusted", op == BOP_TRUST, bt_op_done);
    }
}

static void on_bt_row(GtkListBox *l, GtkListBoxRow *row, gpointer data) {
    (void)l; (void)data;
    BDev *d = g_object_get_data(G_OBJECT(row), "dev");
    if (!d->connected) bt_op(d, d->paired ? BOP_CONNECT : BOP_ADD);
}

static void bt_power_done(GObject *src, GAsyncResult *res, gpointer d) {
    (void)src; (void)d;
    char *err = bt_finish(res);
    if (BT.open) {
        if (err) bt_statusf("Couldn't switch Bluetooth: %s", err);
        bt_load();
    }
    g_free(err);
}

static gboolean on_bt_power(GtkSwitch *sw, gboolean on, gpointer d) {
    (void)sw; (void)d;
    if (!BT.sync && BT.adapter) bt_set(BT.adapter, "org.bluez.Adapter1", "Powered", on, bt_power_done);
    return FALSE;
}

// ---- panel
static void on_bt_scan(GtkButton *b, gpointer d) { (void)b; (void)d; bt_scan(); }

static void spawn_app(const char *const *argv);
static void on_bt_manager(GtkButton *b, gpointer d) {
    (void)b; (void)d;
    manager_close();
    const char *argv[] = {"blueman-manager", NULL};
    spawn_app(argv);
}

static gboolean bt_key(Panel *p, guint kv) {
    if (typing(p)) return FALSE;
    if (kv == GDK_KEY_r) { bt_scan(); return TRUE; }
    if (kv == GDK_KEY_b && BT.adapter) {
        gtk_switch_set_active(GTK_SWITCH(BT.sw), !gtk_switch_get_active(GTK_SWITCH(BT.sw)));
        return TRUE;
    }
    return FALSE;
}

static void bt_build(Panel *p, GtkWidget *body) {
    (void)p;
    gtk_widget_add_css_class(body, "compact");
    GtkWidget *head = HBOX(10, NULL), *ic = lbl("\U000f00af", "icon-sm accent", 0), *t = lbl("Bluetooth", "mid", 0);
    gtk_widget_set_valign(ic, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(t, TRUE);
    gtk_box_append(GTK_BOX(head), ic);
    gtk_box_append(GTK_BOX(head), t);
    BT.scan = gtk_button_new();
    add_classes(BT.scan, "round flat-icon scan-btn");
    gtk_widget_set_valign(BT.scan, GTK_ALIGN_CENTER);
    g_signal_connect(BT.scan, "clicked", G_CALLBACK(on_bt_scan), NULL);
    gtk_box_append(GTK_BOX(head), BT.scan);
    gtk_box_append(GTK_BOX(head), keycap("R"));
    BT.sw = gtk_switch_new();
    gtk_widget_set_valign(BT.sw, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(BT.sw, "Bluetooth on/off (B)");
    g_signal_connect(BT.sw, "state-set", G_CALLBACK(on_bt_power), NULL);
    gtk_box_append(GTK_BOX(head), BT.sw);
    gtk_box_append(GTK_BOX(head), keycap("B"));
    gtk_box_append(GTK_BOX(body), head);
    BT.status = lbl("", "muted caption", 0);
    gtk_label_set_ellipsize(GTK_LABEL(BT.status), PANGO_ELLIPSIZE_NONE);
    gtk_label_set_wrap(GTK_LABEL(BT.status), TRUE);
    gtk_box_append(GTK_BOX(body), BT.status);
    // pairing question
    BT.ask = VBOX(0, NULL);
    BT.ask_lbl = lbl("", "net-name", 0);
    gtk_label_set_ellipsize(GTK_LABEL(BT.ask_lbl), PANGO_ELLIPSIZE_NONE);
    gtk_label_set_wrap(GTK_LABEL(BT.ask_lbl), TRUE);
    BT.ask_entry = gtk_entry_new();
    gtk_widget_add_css_class(BT.ask_entry, "wifi-pw");
    g_signal_connect(BT.ask_entry, "activate", G_CALLBACK(on_bt_ask), GINT_TO_POINTER(1));
    GtkWidget *btns = HBOX(6, "wifi-opts");
    BT.ask_ok = gtk_button_new_with_label("Confirm");
    GtkWidget *no = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(BT.ask_ok, "wifi-opt");
    gtk_widget_add_css_class(no, "wifi-opt");
    g_signal_connect(BT.ask_ok, "clicked", G_CALLBACK(on_bt_ask), GINT_TO_POINTER(1));
    g_signal_connect(no, "clicked", G_CALLBACK(on_bt_ask), NULL);
    gtk_box_append(GTK_BOX(btns), BT.ask_ok);
    gtk_box_append(GTK_BOX(btns), no);
    gtk_box_append(GTK_BOX(BT.ask), BT.ask_lbl);
    gtk_box_append(GTK_BOX(BT.ask), BT.ask_entry);
    gtk_box_append(GTK_BOX(BT.ask), btns);
    gtk_widget_set_visible(BT.ask, FALSE);
    gtk_box_append(GTK_BOX(body), BT.ask);
    BT.list = gtk_list_box_new();
    gtk_widget_add_css_class(BT.list, "wifi-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(BT.list), GTK_SELECTION_NONE);
    g_signal_connect(BT.list, "row-activated", G_CALLBACK(on_bt_row), NULL);
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sc), TRUE);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sc), 400);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), BT.list);
    gtk_box_append(GTK_BOX(body), sc);
    GtkWidget *m = gtk_button_new_with_label("Bluetooth manager…");
    gtk_widget_add_css_class(m, "link-btn");
    g_signal_connect(m, "clicked", G_CALLBACK(on_bt_manager), NULL);
    gtk_box_append(GTK_BOX(body), m);
}

static void bt_opened(Panel *p) {
    (void)p;
    BT.open = TRUE;
    if (!BT.bus && (BT.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL))) bt_agent_export();
    g_clear_pointer(&BT.shown, g_free);
    bt_status(NULL);
    if (BT.busy) bt_statusf("Still working on %s…", BT.op_name);
    if (BT.bus) {
        static const char *sig[][2] = {{"org.freedesktop.DBus.Properties", "PropertiesChanged"},
                                       {"org.freedesktop.DBus.ObjectManager", "InterfacesAdded"},
                                       {"org.freedesktop.DBus.ObjectManager", "InterfacesRemoved"}};
        for (int i = 0; i < 3; i++)
            BT.subs[i] = g_dbus_connection_signal_subscribe(BT.bus, BZ, sig[i][0], sig[i][1], NULL, NULL,
                                                            G_DBUS_SIGNAL_FLAGS_NONE, bt_signal, NULL, NULL);
    }
    bt_load();
}

static void bt_closed(Panel *p) {
    (void)p;
    BT.open = FALSE;
    BT.again = FALSE;
    if (BT.later) { g_source_remove(BT.later); BT.later = 0; }
    for (int i = 0; i < 3; i++)
        if (BT.subs[i]) { g_dbus_connection_signal_unsubscribe(BT.bus, BT.subs[i]); BT.subs[i] = 0; }
    bt_scan_stop();
    bt_ask_end(FALSE);           // an open pairing question counts as "no"
    g_clear_pointer(&BT.open_path, g_free);
}

static Panel btp = {.kind = "bluetooth", .width_em = 26, .bottom = TRUE, .build = bt_build, .opened = bt_opened,
                    .closed = bt_closed, .key = bt_key};
