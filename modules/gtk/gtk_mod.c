/**
 * @file gtk/gtk_mod.c GTK+ UI module
 *
 * Copyright (C) 2015 Charles E. Lehner
 * Copyright (C) 2010 - 2015 Alfred E. Heggestad
 */
#include <time.h>
#include <stdlib.h>
#include <gtk/gtk.h>
#include <gio/gio.h>

#include <re.h>
#include <rem.h>
#include <baresip.h>
#include "gtk_mod.h"

#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/gdkwayland.h>
#endif

/* Since GTK 3.24.35, gtk_window_present() waits for Wayland events
 * (xdg-activation token), see wayland_event_source_raise_priority() */
#if defined(GDK_WINDOWING_WAYLAND) && GTK_CHECK_VERSION(3, 24, 35)
#define WAYLAND_PRESENT_WAITS 1
#endif

#ifdef USE_LIBNOTIFY
#include <libnotify/notify.h>
#endif

#ifdef USE_APPINDICATOR
#ifdef USE_AYATANA_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#else
#include <libappindicator/app-indicator.h>
#endif
#include <libdbusmenu-glib/menuitem.h>
#endif

#if GLIB_CHECK_VERSION(2,40,0) || defined(USE_LIBNOTIFY)
#define USE_NOTIFICATIONS 1
#endif

/* About */
#define COPYRIGHT " Copyright (C) 2010 - 2021 Alfred E. Heggestad et al."
#define COMMENTS "A modular SIP User-Agent with audio and video support"
#define WEBSITE "https://github.com/baresip/baresip"
#define LICENSE "BSD"


/**
 * @defgroup gtk_mod gtk_mod
 *
 * GTK+ Menu-based User-Interface module
 *
 * Creates a tray icon with a menu for making calls.
 *
 */


/* Tray icon type, config gtk_tray_icon */
enum gtk_tray_icon {
	GTK_TRAY_AUTO = 0,   /* auto-detect, see tray_use_indicator() */
	GTK_TRAY_SNI,        /* StatusNotifierItem via AppIndicator */
	GTK_TRAY_XEMBED,     /* GtkStatusIcon (XEmbed system tray) */
};


struct gtk_mod {
	thrd_t thread;
	bool run;
	bool contacts_inited;
	struct mqueue *mq;
	int call_history_length;
	GApplication *app;
	GtkStatusIcon *status_icon;
#ifdef USE_APPINDICATOR
	AppIndicator *indicator;
#endif
	GtkWidget *app_menu;
	GtkWidget *contacts_menu;
	GtkWidget *accounts_menu;
	GtkWidget *history_menu;
	GtkWidget *status_menu;
	GtkWidget *menu_window;
	GtkWidget *menu_button;
	GSList *accounts_menu_group;
	struct dial_dialog *dial_dialog;
	GSList *call_windows;
	GSList *incoming_call_menus;
	bool clean_number;
	bool use_status_icon;
	enum gtk_tray_icon tray_icon;
	bool use_window;
	struct ua *ua_cur;
	bool icon_call_missed;
	bool icon_call_outgoing;
	bool icon_call_incoming;

	/* VU-meter states created before their call window exists, e.g.
	 * when a call is accepted via another UI: the audio (and with it
	 * the VU-meter filters) starts before the window is created on
	 * CALL_ESTABLISHED. References are held, since the audio core may
	 * free the filter states at any time (hold/resume, re-INVITE,
	 * hangup). Keyed by the audio object of the call.
	 * Only accessed from the main (re) thread. */
	struct {
		const struct audio *au;
		struct vumeter_enc *enc;
		struct vumeter_dec *dec;
	} vu_pending;
};

static struct gtk_mod mod_obj;

enum gtk_mod_events {
	MQ_CONNECT,
	MQ_CONNECTATTENDED,
	MQ_QUIT,
	MQ_ANSWER,
	MQ_HANGUP,
	MQ_SELECT_UA,
};

static void answer_activated(GSimpleAction *, GVariant *, gpointer);
static void reject_activated(GSimpleAction *, GVariant *, gpointer);
static void denotify_incoming_call(struct gtk_mod *, struct call *);
static int module_close(void);

static GActionEntry app_entries[] = {
	{"answer", answer_activated, "s", NULL, NULL, {0} },
	{"reject", reject_activated, "s", NULL, NULL, {0} },
};


/*
 * With AppIndicator the menu is exported over D-Bus (dbusmenu) and only
 * visible items are exported, so items added later must be shown.
 * Otherwise all items are shown in popup_menu().
 */
static void tray_menu_item_show(const struct gtk_mod *mod, GtkWidget *item)
{
#ifdef USE_APPINDICATOR
	if (mod->indicator)
		gtk_widget_show_all(item);
#else
	(void)mod;
	(void)item;
#endif
}


#ifdef USE_APPINDICATOR
static gboolean tray_menu_item_destroy_handler(gpointer arg)
{
	gtk_widget_destroy(arg);
	return G_SOURCE_REMOVE;
}
#endif


/*
 * Remove a menu item and destroy it.
 *
 * With AppIndicator, dbusmenu queues events from the panel (e.g. "closed"
 * when the panel closes the menu after Accept/Reject, or a click) and
 * libdbusmenu-gtk handles them later with the plain widget pointer. So
 * remove the item now, which removes it from dbusmenu, but destroy it only
 * after these events (lower priority).
 */
static void tray_menu_item_destroy(struct gtk_mod *mod, GtkWidget *item)
{
#ifdef USE_APPINDICATOR
	if (mod->indicator) {
		GtkWidget *parent = gtk_widget_get_parent(item);

		g_object_ref(item);
		if (parent)
			gtk_container_remove(GTK_CONTAINER(parent), item);
		g_idle_add_full(G_PRIORITY_LOW, tray_menu_item_destroy_handler,
				item, g_object_unref);
		return;
	}
#else
	(void)mod;
#endif
	gtk_widget_destroy(item);
}


static void tray_icon_set(struct gtk_mod *mod, const gchar *icon_name)
{
#ifdef USE_APPINDICATOR
	if (mod->indicator) {
		app_indicator_set_icon_full(mod->indicator, icon_name,
					    "baresip");
		return;
	}
#endif
	gtk_status_icon_set_from_icon_name(mod->status_icon, icon_name);
}


/* GDK lock for GTK thread code that runs outside of GDK events with SNI */
static void tray_lock(const struct gtk_mod *mod)
{
#ifdef USE_APPINDICATOR
	if (mod->indicator)
		gdk_threads_enter();
#else
	(void)mod;
#endif
}


static void tray_unlock(const struct gtk_mod *mod)
{
#ifdef USE_APPINDICATOR
	if (mod->indicator)
		gdk_threads_leave();
#else
	(void)mod;
#endif
}


#ifdef USE_APPINDICATOR
/*
 * GDK lock, recursive
 *
 * The main (re) thread changes GTK widgets with gdk_threads_enter() held,
 * GDK takes it in the GTK thread for its input events. With
 * StatusNotifierItem, menu items are activated over D-Bus (dbusmenu)
 * from other main loop sources, without that lock. So the GTK thread
 * takes it then itself (tray_lock()), also when already held for a GDK
 * event (AppIndicator's GtkStatusIcon fallback), so it must be recursive.
 */
static struct {
	GMutex mutex;
	GCond cond;
	GThread *owner;
	guint depth;
} gdk_lock;


static void gdk_lock_enter(void)
{
	GThread *self = g_thread_self();

	g_mutex_lock(&gdk_lock.mutex);
	while (gdk_lock.owner && gdk_lock.owner != self)
		g_cond_wait(&gdk_lock.cond, &gdk_lock.mutex);
	gdk_lock.owner = self;
	++gdk_lock.depth;
	g_mutex_unlock(&gdk_lock.mutex);
}


static void gdk_lock_leave(void)
{
	g_mutex_lock(&gdk_lock.mutex);
	if (gdk_lock.owner == g_thread_self() && --gdk_lock.depth == 0) {
		gdk_lock.owner = NULL;
		g_cond_broadcast(&gdk_lock.cond);
	}
	g_mutex_unlock(&gdk_lock.mutex);
}
#endif


static void gtk_current_ua_set(struct ua *ua)
{
	mod_obj.ua_cur = ua;
}


static struct ua *gtk_current_ua(void)
{
	if (!mod_obj.ua_cur)
		mod_obj.ua_cur = list_ledata(list_head(uag_list()));

	return mod_obj.ua_cur;
}


/*
 * Queue an answer/reject request to the main thread.
 *
 * Only a copy of the call-id is passed, never the call pointer: the call
 * may be closed and freed by the main thread before the request is
 * handled there. This happens e.g. in ring groups, where the PBX sends a
 * CANCEL to all other phones as soon as one phone answers; if the user
 * clicks Accept at the same moment, the call is already gone when the
 * request arrives. The main thread looks the call up by its id and
 * ignores the request if it no longer exists.
 */
static void push_call_request(struct gtk_mod *mod, int id,
			      const char *call_id)
{
	char *cid = NULL;

	if (str_dup(&cid, call_id))
		return;

	if (mqueue_push(mod->mq, id, cid))
		mem_deref(cid);
}


static void menu_on_about(GtkMenuItem *menuItem, gpointer arg)
{
	struct gtk_mod *mod = arg;
	(void)menuItem;

	tray_lock(mod);
	gtk_show_about_dialog(NULL,
			"program-name", "baresip",
			      "version", baresip_version(),
			"logo-icon-name", "call-start",
			"copyright", COPYRIGHT,
			"comments", COMMENTS,
			"website", WEBSITE,
			"license", LICENSE,
			NULL);
	tray_unlock(mod);
}


static void menu_on_quit(GtkMenuItem *menuItem, gpointer arg)
{
	struct gtk_mod *mod = arg;
	(void)menuItem;

	mqueue_push(mod->mq, MQ_QUIT, 0);
	info("quit from gtk\n");
}


static void menu_on_dial(GtkMenuItem *menuItem, gpointer arg)
{
	struct gtk_mod *mod = arg;
	(void)menuItem;

	tray_lock(mod);
	if (!mod->dial_dialog)
		 mod->dial_dialog = dial_dialog_alloc(mod, NULL);
	dial_dialog_show(mod->dial_dialog);
	tray_unlock(mod);
}


static void menu_on_dial_contact(GtkMenuItem *menuItem, gpointer arg)
{
	struct gtk_mod *mod = arg;
	const char *uri = gtk_menu_item_get_label(menuItem);
	/* Queue dial from the main thread */
	gtk_mod_connect(mod, uri);
}


static void menu_on_dial_history(GtkMenuItem *menuItem, gpointer arg)
{
	struct gtk_mod *mod = arg;
	const char *label = gtk_menu_item_get_label(menuItem);
	char *label_1;
	char buf[256];
	char *uri;

	str_ncpy(buf, label, sizeof(buf));
	label_1 = strchr(buf, '[');
	if (!label_1)
		return;

	label_1 = label_1 + 1;

	uri = strtok(label_1, "]");
	gtk_mod_connect(mod, uri);
}


static void init_contacts_menu(struct gtk_mod *mod)
{
	struct contacts *contacts = baresip_contacts();
	struct le *le;
	GtkWidget *item;
	GtkMenuShell *contacts_menu = GTK_MENU_SHELL(mod->contacts_menu);

	/* Add contacts to submenu */
	for (le = list_head(contact_list(contacts)); le; le = le->next) {
		struct contact *c = le->data;

		item = gtk_menu_item_new_with_label(contact_str(c));
		gtk_menu_shell_append(contacts_menu, item);
		g_signal_connect(G_OBJECT(item), "activate",
				G_CALLBACK(menu_on_dial_contact), mod);
		tray_menu_item_show(mod, item);
	}
}


static void history_menu_add(struct gtk_mod *mod, const char *uri,
			     int call_type, const char *info)
{
	GtkWidget *item, *history_item;
	GtkMenuShell *history_menu = GTK_MENU_SHELL(mod->history_menu);
	char buf[256];
	time_t rawtime = time(NULL);
	struct tm *ptm = localtime(&rawtime);
	GList *list;

	if (mod->call_history_length < 20) {
		mod->call_history_length++;
	}
	else {
		/* Remove old call history */
		list = gtk_container_get_children(GTK_CONTAINER(history_menu));
		history_item = GTK_WIDGET(list->data);
		tray_menu_item_destroy(mod, history_item);
		g_list_free(list);

	}

	re_snprintf(buf, sizeof buf,
			"%s [%s]\n%04d-%02d-%02d %02d:%02d:%02d",
			info, uri, ptm->tm_year + 1900, ptm->tm_mon + 1,
			ptm->tm_mday, ptm->tm_hour, ptm->tm_min, ptm->tm_sec);

	item = gtk_image_menu_item_new_with_label(buf);
	switch (call_type) {
		case CALL_INCOMING:
			gtk_image_menu_item_set_image(
				GTK_IMAGE_MENU_ITEM(item),
				gtk_image_new_from_icon_name(
                                        (mod->icon_call_incoming) ?
					"call-incoming-symbolic" : "go-next",
					GTK_ICON_SIZE_MENU));
			break;
		case CALL_OUTGOING:
			gtk_image_menu_item_set_image(
				GTK_IMAGE_MENU_ITEM(item),
				gtk_image_new_from_icon_name(
					(mod->icon_call_outgoing) ?
					"call-outgoing-symbolic"
						 : "go-previous",
				GTK_ICON_SIZE_MENU));
			break;
		case CALL_MISSED:
			gtk_image_menu_item_set_image(
				GTK_IMAGE_MENU_ITEM(item),
				gtk_image_new_from_icon_name(
					(mod->icon_call_missed) ?
					"call-missed-symbolic" : "call-stop",
					GTK_ICON_SIZE_MENU));
			break;
		case CALL_REJECTED:
			gtk_image_menu_item_set_image(
				GTK_IMAGE_MENU_ITEM(item),
				gtk_image_new_from_icon_name(
					"window-close", GTK_ICON_SIZE_MENU));
			break;
		default:
			gtk_image_menu_item_set_image(
				GTK_IMAGE_MENU_ITEM(item),
				gtk_image_new_from_icon_name(
					"call-start", GTK_ICON_SIZE_MENU));
			break;
	}
	gtk_menu_shell_append(history_menu, item);
	g_signal_connect(G_OBJECT(item), "activate",
		G_CALLBACK(menu_on_dial_history), mod);
	tray_menu_item_show(mod, item);
}


static void menu_on_account_toggled(GtkCheckMenuItem *menu_item,
				    struct gtk_mod *mod)
{
	struct ua *ua = g_object_get_data(G_OBJECT(menu_item), "ua");
	if (gtk_check_menu_item_get_active(menu_item))
		mqueue_push(mod->mq, MQ_SELECT_UA, ua);
}


static void menu_on_presence_set(GtkMenuItem *item, struct gtk_mod *mod)
{
	struct le *le;
	void *type = g_object_get_data(G_OBJECT(item), "presence");
	enum presence_status status = GPOINTER_TO_UINT(type);
	(void)mod;

	for (le = list_head(uag_list()); le; le = le->next) {
		struct ua *ua = le->data;
		ua_presence_status_set(ua, status);
	}
}


#ifdef USE_NOTIFICATIONS
static void menu_on_incoming_call_answer(GtkMenuItem *menuItem,
		struct gtk_mod *mod)
{
	const char *cid = g_object_get_data(G_OBJECT(menuItem), "call-id");
	push_call_request(mod, MQ_ANSWER, cid);
}


static void menu_on_incoming_call_reject(GtkMenuItem *menuItem,
		struct gtk_mod *mod)
{
	const char *cid = g_object_get_data(G_OBJECT(menuItem), "call-id");
	push_call_request(mod, MQ_HANGUP, cid);
}
#endif


static GtkMenuItem *accounts_menu_new_item(struct gtk_mod *mod,
					   const struct ua *ua,
					   const char *label, bool active)
{
	GtkMenuShell *accounts_menu = GTK_MENU_SHELL(mod->accounts_menu);
	GtkWidget *item;
	GSList *group = mod->accounts_menu_group;

	item = gtk_radio_menu_item_new_with_label(group, label);
	group = gtk_radio_menu_item_get_group(
			GTK_RADIO_MENU_ITEM (item));
	if (active)
		gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item),
				TRUE);
	g_object_set_data(G_OBJECT(item), "ua", (void *)ua);
	g_signal_connect(item, "toggled",
			G_CALLBACK(menu_on_account_toggled), mod);
	gtk_menu_shell_append(accounts_menu, item);
	mod->accounts_menu_group = group;
	tray_menu_item_show(mod, item);

	return GTK_MENU_ITEM(item);
}


static GtkMenuItem *accounts_menu_add_item(struct gtk_mod *mod,
						struct ua *ua)
{
	char buf[256];

	re_snprintf(buf, sizeof buf, "%s%s", account_aor(ua_account(ua)),
			ua_isregistered(ua) ? " (OK)" : "");

	return accounts_menu_new_item(mod, ua, buf, ua == gtk_current_ua());
}


static GtkMenuItem *accounts_menu_find_item(struct gtk_mod *mod,
					    const struct ua *ua)
{
	GList *items = gtk_container_get_children(
				GTK_CONTAINER(mod->accounts_menu));
	GtkMenuItem *item = NULL;
	GList *l;

	for (l = items; l; l = l->next) {
		if (ua == g_object_get_data(G_OBJECT(l->data), "ua")) {
			item = l->data;
			break;
		}
	}

	g_list_free(items);
	return item;
}


static GtkMenuItem *accounts_menu_get_item(struct gtk_mod *mod,
					   struct ua *ua)
{
	GtkMenuItem *item = accounts_menu_find_item(mod, ua);

	/* Add new account not yet in menu */
	return item ? item : accounts_menu_add_item(mod, ua);
}


/* The account item may not exist yet, then it is added (as current) */
static void accounts_menu_set_label(struct gtk_mod *mod, const struct ua *ua,
				    const char *label, bool current)
{
	GtkMenuItem *item = accounts_menu_find_item(mod, ua);

	if (!item)
		item = accounts_menu_new_item(mod, ua, label, current);

	gtk_menu_item_set_label(item, label);
}


/*
 * Incoming call submenu. Items are matched by call-id, the call may
 * already be gone when the menu is changed.
 */
static void incoming_call_menu_add(struct gtk_mod *mod, const char *cid,
				   const char *peeruri)
{
	GtkWidget *call_menu;
	GtkWidget *call_item;
	GtkWidget *menu_item;

	call_menu = gtk_menu_new();
	call_item = gtk_menu_item_new_with_mnemonic("_Incoming call");
	g_object_set_data_full(G_OBJECT(call_item), "call-id",
			       g_strdup(cid), g_free);
	gtk_menu_item_set_submenu(GTK_MENU_ITEM(call_item), call_menu);
	gtk_menu_shell_prepend(GTK_MENU_SHELL(mod->app_menu), call_item);
	mod->incoming_call_menus = g_slist_append(mod->incoming_call_menus,
						  call_item);

	menu_item = gtk_menu_item_new_with_label(peeruri);
	gtk_widget_set_sensitive(menu_item, FALSE);
	gtk_menu_shell_append(GTK_MENU_SHELL(call_menu), menu_item);

	menu_item = gtk_menu_item_new_with_mnemonic("_Accept");
	g_object_set_data_full(G_OBJECT(menu_item), "call-id",
			       g_strdup(cid), g_free);
	g_signal_connect(G_OBJECT(menu_item), "activate",
			G_CALLBACK(menu_on_incoming_call_answer), mod);
	gtk_menu_shell_append(GTK_MENU_SHELL(call_menu), menu_item);

	menu_item = gtk_menu_item_new_with_mnemonic("_Reject");
	g_object_set_data_full(G_OBJECT(menu_item), "call-id",
			       g_strdup(cid), g_free);
	g_signal_connect(G_OBJECT(menu_item), "activate",
			G_CALLBACK(menu_on_incoming_call_reject), mod);
	gtk_menu_shell_append(GTK_MENU_SHELL(call_menu), menu_item);

	tray_menu_item_show(mod, call_menu);
	tray_menu_item_show(mod, call_item);
}


static void incoming_call_menu_remove(struct gtk_mod *mod, const char *cid)
{
	GSList *item, *next;

	for (item = mod->incoming_call_menus; item; item = next) {
		GtkWidget *menu_item = item->data;
		next = item->next;

		if (!g_strcmp0(cid, g_object_get_data(G_OBJECT(menu_item),
						       "call-id"))) {
			tray_menu_item_destroy(mod, menu_item);
			mod->incoming_call_menus =
				g_slist_delete_link(mod->incoming_call_menus,
							item);
		}
	}
}


/*
 * Tray changes requested by the main (re) thread.
 *
 * With StatusNotifierItem, dbusmenu exports the GTK menu over D-Bus from
 * the GTK thread and mirrors every menu change into its own objects, so
 * the menu must only be changed there: the main thread passes the change
 * with copied data. With GtkStatusIcon the change is done directly, as
 * before, with the GDK lock held by the caller.
 */
enum tray_job_type {
	TRAY_JOB_INCOMING_ADD,     /* a: call-id, b: peer URI    */
	TRAY_JOB_INCOMING_REMOVE,  /* a: call-id                 */
	TRAY_JOB_HISTORY,          /* a: URI, b: info, call_type */
	TRAY_JOB_ACCOUNT,          /* a: label, ua, current      */
	TRAY_JOB_ICON,             /* a: icon name               */
};

struct tray_job {
	struct gtk_mod *mod;
	enum tray_job_type type;
	char *a;
	char *b;
	int call_type;
	const struct ua *ua;       /* compared only, never dereferenced */
	bool current;
};


static struct tray_job *tray_job_new(struct gtk_mod *mod,
				     enum tray_job_type type,
				     const char *a, const char *b)
{
	struct tray_job *job = g_new0(struct tray_job, 1);

	job->mod  = mod;
	job->type = type;
	job->a    = g_strdup(a);
	job->b    = g_strdup(b);

	return job;
}


static void tray_job_free(gpointer arg)
{
	struct tray_job *job = arg;

	g_free(job->a);
	g_free(job->b);
	g_free(job);
}


static void tray_job_run(struct tray_job *job)
{
	struct gtk_mod *mod = job->mod;

	switch (job->type) {

	case TRAY_JOB_INCOMING_ADD:
		incoming_call_menu_add(mod, job->a, job->b);
		break;

	case TRAY_JOB_INCOMING_REMOVE:
		incoming_call_menu_remove(mod, job->a);
		break;

	case TRAY_JOB_HISTORY:
		history_menu_add(mod, job->a, job->call_type, job->b);
		break;

	case TRAY_JOB_ACCOUNT:
		accounts_menu_set_label(mod, job->ua, job->a, job->current);
		break;

	case TRAY_JOB_ICON:
		tray_icon_set(mod, job->a);
		break;
	}
}


#ifdef USE_APPINDICATOR
static gboolean tray_job_handler(gpointer arg)
{
	struct tray_job *job = arg;

	tray_lock(job->mod);
	tray_job_run(job);
	tray_unlock(job->mod);

	return G_SOURCE_REMOVE;
}
#endif


static void tray_job_post(struct tray_job *job)
{
#ifdef USE_APPINDICATOR
	if (job->mod->indicator) {
		/* always runs in the GTK thread, in order */
		g_idle_add_full(G_PRIORITY_DEFAULT, tray_job_handler, job,
				tray_job_free);
		return;
	}
#endif
	tray_job_run(job);
	tray_job_free(job);
}


static void add_history_menu_item(struct gtk_mod *mod, const char *uri,
				  int call_type, const char *info)
{
	struct tray_job *job;

	job = tray_job_new(mod, TRAY_JOB_HISTORY, uri, info);
	job->call_type = call_type;
	tray_job_post(job);
}


static void update_current_accounts_menu_item(struct gtk_mod *mod)
{
	GtkMenuItem *item = accounts_menu_get_item(mod, gtk_current_ua());

	gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), TRUE);
}


static void update_ua_presence(struct gtk_mod *mod)
{
	GtkCheckMenuItem *item = 0;
	enum presence_status cur_status;
	void *status;
	GtkContainer *status_menu_cont = GTK_CONTAINER(mod->status_menu);
	GList *items = gtk_container_get_children(status_menu_cont);
	GList *it;

	cur_status = ua_presence_status(gtk_current_ua());

	for (it = items; it; it = it->next) {
		item = it->data;
		status = g_object_get_data(G_OBJECT(item), "presence");
		if (cur_status == GPOINTER_TO_UINT(status))
			break;
	}
	g_list_free(items);
	if (!item)
		return;

	gtk_check_menu_item_set_active(item, TRUE);
}


static const char *ua_event_reg_str(enum bevent_ev ev)
{
	switch (ev) {

	case BEVENT_REGISTERING:      return "registering";
	case BEVENT_REGISTER_OK:      return "OK";
	case BEVENT_REGISTER_FAIL:    return "ERR";
	case BEVENT_UNREGISTERING:    return "unregistering";
	default: return "?";
	}
}


static void accounts_menu_set_status(struct gtk_mod *mod,
					struct ua *ua, enum bevent_ev ev)
{
	struct tray_job *job;
	char buf[256];
	re_snprintf(buf, sizeof buf, "%s (%s)", account_aor(ua_account(ua)),
			ua_event_reg_str(ev));

	job = tray_job_new(mod, TRAY_JOB_ACCOUNT, buf, NULL);
	job->ua = ua;
	job->current = ua == gtk_current_ua();
	tray_job_post(job);
}


#ifdef USE_NOTIFICATIONS
static void notify_incoming_call(struct gtk_mod *mod,
		struct call *call)
{
	char title[128];
	const char *msg = call_peeruri(call);

#if defined(USE_LIBNOTIFY)
	NotifyNotification *notification;
#elif GLIB_CHECK_VERSION(2,40,0)
	char id[64];
	GVariant *target;
	GNotification *notification;
#endif

	re_snprintf(title, sizeof title, "Incoming call from %s",
					call_peername(call));

#if defined(USE_LIBNOTIFY)

	if (!notify_is_initted())
		return;
	notification = notify_notification_new(title, msg, "baresip");
	notify_notification_set_urgency(notification, NOTIFY_URGENCY_CRITICAL);
	notify_notification_show(notification, NULL);
	g_object_unref(notification);

#elif GLIB_CHECK_VERSION(2,40,0)
	notification = g_notification_new(title);

	re_snprintf(id, sizeof id, "incoming-call-%p", call);
	id[sizeof id - 1] = '\0';

#if GLIB_CHECK_VERSION(2,42,0)
	g_notification_set_priority(notification,
			G_NOTIFICATION_PRIORITY_URGENT);
#else
	g_notification_set_urgent(notification, TRUE);
#endif

	target = g_variant_new_string(call_id(call));
	g_notification_set_body(notification, msg);
	g_notification_add_button_with_target_value(notification,
			"Answer", "app.answer", target);
	g_notification_add_button_with_target_value(notification,
			"Reject", "app.reject", target);
	g_application_send_notification(mod->app, id, notification);
	g_object_unref(notification);

#else
	(void)msg;
	(void)title;
#endif

	tray_job_post(tray_job_new(mod, TRAY_JOB_INCOMING_ADD,
				   call_id(call), call_peeruri(call)));
}
#endif


static void denotify_incoming_call(struct gtk_mod *mod, struct call *call)
{
#if GLIB_CHECK_VERSION(2,40,0)
	char id[64];

	re_snprintf(id, sizeof id, "incoming-call-%p", call);
	id[sizeof id - 1] = '\0';
	g_application_withdraw_notification(mod->app, id);
#endif

	tray_job_post(tray_job_new(mod, TRAY_JOB_INCOMING_REMOVE,
				   call_id(call), NULL));
}


static void answer_activated(GSimpleAction *action, GVariant *parameter,
			     gpointer arg)
{
	struct gtk_mod *mod = arg;
	(void)action;

	push_call_request(mod, MQ_ANSWER,
			  g_variant_get_string(parameter, NULL));
}


static void reject_activated(GSimpleAction *action, GVariant *parameter,
				gpointer arg)
{
	struct gtk_mod *mod = arg;
	(void)action;

	push_call_request(mod, MQ_HANGUP,
			  g_variant_get_string(parameter, NULL));
}


static void vu_pending_clear(struct gtk_mod *mod)
{
	mod->vu_pending.au  = NULL;
	mod->vu_pending.enc = mem_deref(mod->vu_pending.enc);
	mod->vu_pending.dec = mem_deref(mod->vu_pending.dec);
}


/* Find the call window whose call owns the given audio object */
static struct call_window *find_call_window_for_audio(struct gtk_mod *mod,
						      const struct audio *au)
{
	GSList *wins;

	for (wins = mod->call_windows; wins; wins = wins->next) {
		struct call_window *win = wins->data;

		if (call_window_is_for_audio(win, au))
			return win;
	}

	return NULL;
}


/* Hand over VU-meter states that were created before the window existed */
static void vu_pending_attach(struct gtk_mod *mod, struct call_window *win,
			      struct call *call)
{
	if (!win || !call || !mod->vu_pending.au ||
	    mod->vu_pending.au != call_audio(call))
		return;

	if (mod->vu_pending.enc)
		call_window_set_vu_enc(win, mod->vu_pending.enc);
	if (mod->vu_pending.dec)
		call_window_set_vu_dec(win, mod->vu_pending.dec);

	vu_pending_clear(mod);
}


static struct call_window *new_call_window(struct gtk_mod *mod,
						struct call *call)
{
	struct call_window *win = call_window_new(call, mod, NULL);
	if (call && win) {
		mod->call_windows = g_slist_append(mod->call_windows, win);
		vu_pending_attach(mod, win, call);
	}
	return win;
}


static struct call_window *new_call_transfer_window(struct gtk_mod *mod,
						struct call *call,
						struct call *attended_call)
{
	struct call_window *win = call_window_new(call, mod, attended_call);
	if (call && win) {
		mod->call_windows = g_slist_append(mod->call_windows, win);
		vu_pending_attach(mod, win, call);
	}
	return win;
}


static struct call_window *get_call_window(struct gtk_mod *mod,
						struct call *call)
{
	GSList *wins;

	for (wins = mod->call_windows; wins; wins = wins->next) {
		struct call_window *win = wins->data;

		if (call_window_is_for_call(win, call))
			return win;
	}

	return NULL;
}


static struct call_window *get_create_call_window(struct gtk_mod *mod,
						  struct call *call)
{
	struct call_window *win = get_call_window(mod, call);
	if (!win)
		win = new_call_window(mod, call);
	return win;
}


void gtk_mod_call_window_closed(struct gtk_mod *mod, struct call_window *win)
{
	if (!mod)
		return;

	mod->call_windows = g_slist_remove(mod->call_windows, win);
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	struct gtk_mod *mod = arg;
	struct call_window *win;
	struct ua   *ua   = bevent_get_ua(event);
	struct call *call = bevent_get_call(event);
	const char  *txt  = bevent_get_text(event);

	gdk_threads_enter();

	switch (ev) {

	case BEVENT_REGISTERING:
	case BEVENT_UNREGISTERING:
	case BEVENT_REGISTER_OK:
	case BEVENT_REGISTER_FAIL:
		accounts_menu_set_status(mod, ua, ev);
		break;

#ifdef USE_NOTIFICATIONS
	case BEVENT_CALL_INCOMING:
		notify_incoming_call(mod, call);
		break;
#endif

	case BEVENT_CALL_CLOSED:
		if (mod->vu_pending.au &&
		    mod->vu_pending.au == call_audio(call))
			vu_pending_clear(mod);

		win = get_call_window(mod, call);
		if (win)
			call_window_closed(win, txt);
		denotify_incoming_call(mod, call);
		if (!call_is_outgoing(call)
			&& call_state(call) != CALL_STATE_TERMINATED
			&& call_state(call) != CALL_STATE_ESTABLISHED) {
			add_history_menu_item(mod,
				call_peeruri(call),
				CALL_MISSED, call_peername(call));

			if (mod->use_status_icon)
				tray_job_post(tray_job_new(mod, TRAY_JOB_ICON,
					(mod->icon_call_missed) ?
					"call-missed-symbolic" : "call-stop",
					NULL));

			if (mod->use_window)
				gtk_button_set_image(
					GTK_BUTTON(mod->menu_button),
					gtk_image_new_from_icon_name(
						(mod->icon_call_missed) ?
					"call-missed-symbolic" : "call-stop",
					GTK_ICON_SIZE_SMALL_TOOLBAR));
		}
		break;

	case BEVENT_CALL_RINGING:
		win = get_create_call_window(mod, call);
		if (win)
			call_window_ringing(win);
		break;

	case BEVENT_CALL_PROGRESS:
		win = get_create_call_window(mod, call);
		if (win)
			call_window_progress(win);
		break;

	case BEVENT_CALL_ESTABLISHED:
		win = get_create_call_window(mod, call);
		if (win)
			call_window_established(win);
		denotify_incoming_call(mod, call);
		break;

	case BEVENT_CALL_TRANSFER_FAILED:
		win = get_create_call_window(mod, call);
		if (win)
			call_window_transfer_failed(win, txt);
		break;

	case BEVENT_SHUTDOWN:
		/* ua_destroy() flushes the calls without CALL_CLOSED */
		for (GSList *w = mod->call_windows; w; w = w->next)
			call_window_ua_shutdown(w->data, ua);
		break;

	default:
		break;
	}

	gdk_threads_leave();
}


#ifdef USE_NOTIFICATIONS
static void message_handler(struct ua *ua,
				const struct pl *peer, const struct pl *ctype,
				struct mbuf *body, void *arg)
{
	struct gtk_mod *mod = arg;
	char title[128];
	char msg[512];

#if GLIB_CHECK_VERSION(2,40,0)
	GNotification *notification;
#elif defined(USE_LIBNOTIFY)
	NotifyNotification *notification;
#endif

	(void)ua;
	(void)ctype;


	/* Display notification of chat */

	re_snprintf(title, sizeof title, "Chat from %r", peer);
	title[sizeof title - 1] = '\0';

	re_snprintf(msg, sizeof msg, "%b",
			mbuf_buf(body), mbuf_get_left(body));

#if GLIB_CHECK_VERSION(2,40,0)
	notification = g_notification_new(title);
	g_notification_set_body(notification, msg);
	g_application_send_notification(mod->app, NULL, notification);
	g_object_unref(notification);

#elif defined(USE_LIBNOTIFY)
	(void)mod;

	if (!notify_is_initted())
		return;
	notification = notify_notification_new(title, msg, "baresip");
	notify_notification_show(notification, NULL);
	g_object_unref(notification);
#endif
}
#endif


static void app_menu_update(struct gtk_mod *mod)
{
	if (!mod->contacts_inited) {
		init_contacts_menu(mod);
		mod->contacts_inited = TRUE;
	}

	/* Update things that may have been changed through another UI */
	update_current_accounts_menu_item(mod);
	update_ua_presence(mod);
}


static void popup_menu(struct gtk_mod *mod, GdkEventButton *event)
{
	(void)event;
	app_menu_update(mod);

	gtk_widget_show_all(mod->app_menu);

	gtk_menu_popup_at_pointer(GTK_MENU(mod->app_menu), NULL);
}


#ifdef USE_APPINDICATOR
/*
 * The tray menu is about to be opened. This replaces the button press
 * on the GtkStatusIcon: update the menu and reset the tray icon.
 */
static void indicator_menu_opening(struct gtk_mod *mod)
{
	tray_lock(mod);
	app_menu_update(mod);
	tray_icon_set(mod, "call-start");
	tray_unlock(mod);
}


/* StatusNotifierItem host: AboutToShow(0) on the root menu */
static gboolean indicator_on_about_to_show(GObject *root, gpointer arg)
{
	(void)root;
	indicator_menu_opening(arg);
	return FALSE;
}


/* StatusNotifierItem host: Event(0, "opened") on the root menu */
static gboolean indicator_on_opened(GObject *root, const gchar *name,
				    GVariant *value, guint timestamp,
				    gpointer arg)
{
	(void)root;
	(void)name;
	(void)value;
	(void)timestamp;
	indicator_menu_opening(arg);
	return FALSE;
}


/* No StatusNotifierItem host: AppIndicator falls back to a GtkStatusIcon
 * and pops up the menu itself */
static void indicator_on_menu_map(GtkWidget *menu, gpointer arg)
{
	(void)menu;
	indicator_menu_opening(arg);
}


/*
 * dbusmenu marks an entry as submenu only once its first child is added.
 * Plasma creates a submenu only for entries that are marked when it reads
 * the menu, so contacts (added on first open) and call history (empty
 * until the first call) would never become accessible. Mark all entries
 * with a submenu, also empty ones, like GTK shows them.
 */
static void indicator_mark_submenus(GtkWidget *menu, DbusmenuMenuitem *root)
{
	GList *widgets = gtk_container_get_children(GTK_CONTAINER(menu));
	GList *items = dbusmenu_menuitem_get_children(root);
	GList *w, *i;

	if (g_list_length(widgets) != g_list_length(items)) {
		warning("gtk: tray menu: %u widgets, %u dbusmenu items\n",
			g_list_length(widgets), g_list_length(items));
		goto out;
	}

	for (w = widgets, i = items; w && i; w = w->next, i = i->next) {
		if (!GTK_IS_MENU_ITEM(w->data) ||
		    !gtk_menu_item_get_submenu(GTK_MENU_ITEM(w->data)))
			continue;

		dbusmenu_menuitem_property_set(DBUSMENU_MENUITEM(i->data),
				DBUSMENU_MENUITEM_PROP_CHILD_DISPLAY,
				DBUSMENU_MENUITEM_CHILD_DISPLAY_SUBMENU);
	}

 out:
	g_list_free(widgets);
}


static void indicator_init(struct gtk_mod *mod)
{
	GObject *server = NULL;
	GObject *root = NULL;

	gtk_widget_show_all(mod->app_menu);
	app_indicator_set_menu(mod->indicator, GTK_MENU(mod->app_menu));

	g_object_get(mod->indicator, "dbus-menu-server", &server, NULL);
	if (server) {
		g_object_get(server, "root-node", &root, NULL);
		g_object_unref(server);
	}

	if (root) {
		indicator_mark_submenus(mod->app_menu,
					DBUSMENU_MENUITEM(root));
		g_signal_connect(root, "about-to-show",
				 G_CALLBACK(indicator_on_about_to_show), mod);
		g_signal_connect(root, "event::opened",
				 G_CALLBACK(indicator_on_opened), mod);
		g_object_unref(root);
	}
	else {
		warning("gtk: tray menu has no dbusmenu root\n");
	}

	g_signal_connect(mod->app_menu, "map",
			 G_CALLBACK(indicator_on_menu_map), mod);

	app_indicator_set_status(mod->indicator, APP_INDICATOR_STATUS_ACTIVE);
}


static bool session_is_wayland(void)
{
	const char *type = getenv("XDG_SESSION_TYPE");

#ifdef GDK_WINDOWING_WAYLAND
	if (GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()))
		return true;
#endif
	/* GDK may run on Xwayland (GDK_BACKEND=x11) in a Wayland session */
	if (type && 0 == str_casecmp(type, "wayland"))
		return true;

	if (type && 0 == str_casecmp(type, "x11"))
		return false;

	return getenv("WAYLAND_DISPLAY") != NULL;
}


/*
 * Choose StatusNotifierItem (AppIndicator) or XEmbed (GtkStatusIcon):
 * Wayland has no XEmbed tray, only proxies (e.g. Plasma's xembedsniproxy),
 * X11 keeps the XEmbed tray icon as before.
 */
static bool tray_use_indicator(const struct gtk_mod *mod, const char **why)
{
	switch (mod->tray_icon) {

	case GTK_TRAY_SNI:
		*why = "gtk_tray_icon sni";
		return true;

	case GTK_TRAY_XEMBED:
		*why = "gtk_tray_icon xembed";
		return false;

	default:
		break;
	}

	if (session_is_wayland()) {
		*why = "Wayland session";
		return true;
	}

	*why = "X11 session";
	return false;
}


/* Create the AppIndicator if chosen, otherwise GtkStatusIcon is used */
static bool indicator_new(struct gtk_mod *mod)
{
	const char *why = "";
	bool sni = tray_use_indicator(mod, &why);

	info("gtk: tray icon via %s (%s)\n",
	     sni ? "StatusNotifierItem" : "XEmbed", why);
	if (!sni)
		return false;

	/* Same as app_indicator_new(), which logs a deprecation warning
	 * since libayatana-appindicator 0.5.94.
	 * The menu is attached in indicator_init() once it is built. */
	mod->indicator = g_object_new(APP_INDICATOR_TYPE,
				      "id", "baresip",
				      "category", "Communications",
				      "icon-name", "call-start",
				      NULL);
	app_indicator_set_title(mod->indicator, "baresip");

#ifdef GDK_WINDOWING_WAYLAND
	/* Without a StatusNotifierItem host, AppIndicator falls back to a
	 * GtkStatusIcon, which does not exist on Wayland (only logs GTK
	 * criticals) */
	if (GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()))
		APP_INDICATOR_GET_CLASS(mod->indicator)->fallback = NULL;
#endif

	return true;
}
#else
static bool indicator_new(struct gtk_mod *mod)
{
	(void)mod;
	return false;
}
#endif


static gboolean status_icon_on_button_press(GtkStatusIcon *status_icon,
						GdkEventButton *event,
						struct gtk_mod *mod)
{
	popup_menu(mod, event);
	gtk_status_icon_set_from_icon_name(status_icon, "call-start");
	return TRUE;
}

static gboolean menu_button_on_button_press(GtkWidget *button,
						GdkEventButton *event,
						struct gtk_mod *mod)
{
	popup_menu(mod, event);
	gtk_button_set_image(GTK_BUTTON(button),
		gtk_image_new_from_icon_name("call-start",
		GTK_ICON_SIZE_SMALL_TOOLBAR));
	return TRUE;
}


int gtk_mod_connect(struct gtk_mod *mod, const char *uri)
{
	char *uric = NULL;
	struct pl url_pl;
	int err = 0;

	pl_set_str(&url_pl, uri);
	if (!mod)
		return ENOMEM;

	err = account_uri_complete_strdup(ua_account(mod->ua_cur),
							&uric, &url_pl);
	if (err)
		goto out;

	err = mqueue_push(mod->mq, MQ_CONNECT, uric);

out:
	return err;
}


int gtk_mod_connect_attended(struct gtk_mod *mod, const char *uri,
					struct call *attended_call)
{
	struct attended_transfer_store *ats;
	char *uric = NULL;
	struct pl url_pl;
	int err = 0;

	pl_set_str(&url_pl, uri);
	if (!mod)
		return ENOMEM;

	ats = mem_zalloc(sizeof(struct attended_transfer_store), NULL);
	if (!ats)
		return ENOMEM;

	err = account_uri_complete_strdup(ua_account(mod->ua_cur),
							&uric, &url_pl);
	if (err)
		goto out;

	ats->uri = (char *)uric;
	ats->attended_call = attended_call;

	err = mqueue_push(mod->mq, MQ_CONNECTATTENDED, ats);

out:
	return err;
}


bool gtk_mod_clean_number(struct gtk_mod *mod)
{
	if (!mod)
		return false;
	return mod->clean_number;
}


static void warning_dialog(const char *title, const char *fmt, ...)
{
	va_list ap;
	char msg[512];
	GtkWidget *dialog;

	va_start(ap, fmt);
	(void)re_vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);

	dialog = gtk_message_dialog_new(NULL, 0, GTK_MESSAGE_ERROR,
			GTK_BUTTONS_CLOSE, "%s", title);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
			"%s", msg);
	g_signal_connect_swapped(G_OBJECT(dialog), "response",
			G_CALLBACK(gtk_widget_destroy), dialog);
	gtk_window_set_title(GTK_WINDOW(dialog), title);
	gtk_widget_show(dialog);
}


static void mqueue_handler(int id, void *data, void *arg)
{
	struct gtk_mod *mod = arg;
	const char *uri;
	struct call *call;
	struct attended_transfer_store *ats;
	int err;
	struct ua *ua = gtk_current_ua();

	switch ((enum gtk_mod_events)id) {

	case MQ_CONNECT:
		uri = data;
		err = ua_connect(ua, &call, NULL, uri, VIDMODE_ON);
		gdk_threads_enter();
		add_history_menu_item(mod, uri, CALL_OUTGOING, "");
		gdk_threads_leave();
		if (err) {
			gdk_threads_enter();
			warning_dialog("Call failed",
					"Connecting to \"%s\" failed.\n"
					"Error: %m", uri, err);
			gdk_threads_leave();
			break;
		}
		gdk_threads_enter();
		err = new_call_window(mod, call) == NULL;
		gdk_threads_leave();
		if (err) {
			ua_hangup(ua, call, 500, "Server Error");
		}
		mem_deref(data);
		break;

	case MQ_CONNECTATTENDED:
		ats = data;
		err = ua_connect(ua, &call, NULL, ats->uri, VIDMODE_ON);
		gdk_threads_enter();
		add_history_menu_item(mod, ats->uri, CALL_OUTGOING, "");
		gdk_threads_leave();
		if (err) {
			gdk_threads_enter();
			warning_dialog("Call failed",
				       "Connecting to \"%s\" failed.\n"
				       "Error: %m", ats->uri, err);
			gdk_threads_leave();
			break;
		}
		gdk_threads_enter();
		err = new_call_transfer_window(mod, call,
						ats->attended_call) == NULL;
		gdk_threads_leave();
		if (err) {
			ua_hangup(ua, call, 500, "Server Error");
		}
		mem_deref(ats->uri);
		mem_deref(data);
		break;

	case MQ_HANGUP:
		call = uag_call_find(data);
		mem_deref(data);
		if (!call)
			break;

		gdk_threads_enter();
		denotify_incoming_call(mod, call);
		add_history_menu_item(mod, call_peeruri(call), CALL_REJECTED,
				      call_peername(call));
		gdk_threads_leave();
		ua_hangup(ua, call, 0, NULL);
		break;

	case MQ_QUIT:
		ua_stop_all(false);
		break;

	case MQ_ANSWER:
		call = uag_call_find(data);
		mem_deref(data);
		if (!call)
			break;

		gdk_threads_enter();
		denotify_incoming_call(mod, call);
		gdk_threads_leave();
		err = ua_answer(ua, call, VIDMODE_ON);
		gdk_threads_enter();
		add_history_menu_item(mod, call_peeruri(call),
				CALL_INCOMING, call_peername(call));
		gdk_threads_leave();
		if (err) {
			gdk_threads_enter();
			warning_dialog("Call failed",
					"Answering the call "
					"from \"%s\" failed.\n"
					"Error: %m",
					call_peername(call), err);
			gdk_threads_leave();
			break;
		}

		gdk_threads_enter();
		err = new_call_window(mod, call) == NULL;
		gdk_threads_leave();
		if (err) {
			ua_hangup(ua, call, 500, "Server Error");
		}
		break;

	case MQ_SELECT_UA:
		ua = data;
		gtk_current_ua_set(ua);
		break;
	}
}


#ifdef WAYLAND_PRESENT_WAITS
/*
 * The main (re) thread calls GTK with the GDK lock held, which may wait
 * for Wayland events, e.g. gtk_window_present() does a roundtrip. GDK's
 * Wayland event source prepares a read before poll() and completes it in
 * its check(). GLib skips that check in an iteration where a source with
 * higher priority is ready (G_PRIORITY_HIGH, e.g. GDBus, GDK frame clock).
 * The read then stays pending while the GTK thread dispatches and waits
 * for the GDK lock, and the roundtrip in the main thread waits for that
 * read: deadlock. Give the event source the highest priority, so that
 * its check always runs.
 */
static void wayland_event_source_raise_priority(void)
{
	GMainContext *ctx = g_main_context_default();
	guint id;

	if (!GDK_IS_WAYLAND_DISPLAY(gdk_display_get_default()))
		return;

	/* GDK has no getter for it, but names it */
	for (id = 1; id <= 1024; id++) {
		GSource *src = g_main_context_find_source_by_id(ctx, id);
		const char *name = src ? g_source_get_name(src) : NULL;

		if (name && g_str_has_prefix(name,
					     "GDK Wayland Event source")) {
			g_source_set_priority(src, G_PRIORITY_HIGH - 1);
			return;
		}
	}

	warning("gtk: GDK Wayland event source not found\n");
}
#endif


static int gtk_thread(void *arg)
{
	struct gtk_mod *mod = arg;
	GtkMenuShell *app_menu;
	GtkWidget *item;
	GError *err = NULL;
	struct le *le;
	GtkIconTheme *theme;

#ifdef USE_APPINDICATOR
	gdk_threads_set_lock_functions(gdk_lock_enter, gdk_lock_leave);
#endif
	gdk_threads_init();
	gtk_init(0, NULL);
#ifdef WAYLAND_PRESENT_WAITS
	wayland_event_source_raise_priority();
#endif

	g_set_application_name("baresip");
	mod->app = g_application_new("com.github.baresip",
					G_APPLICATION_FLAGS_NONE);

	g_application_register(G_APPLICATION (mod->app), NULL, &err);
	if (err != NULL) {
		warning ("Unable to register GApplication: %s",
				err->message);
		g_error_free(err);
		err = NULL;
	}

#ifdef USE_LIBNOTIFY
	notify_init("baresip");
#endif

	if (mod->use_window)
	{
		mod->menu_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
		gtk_window_set_title(
			GTK_WINDOW(mod->menu_window), "BareSIP GTK");
		gtk_window_set_default_size(
			GTK_WINDOW(mod->menu_window), 350, 50);
		gtk_window_set_default_icon_name(
			"call-start");

		mod->menu_button = gtk_button_new_from_icon_name(
			"call-start", GTK_ICON_SIZE_BUTTON);
		g_signal_connect(G_OBJECT(mod->menu_button),
				"button_press_event",
				G_CALLBACK(menu_button_on_button_press), mod);
		gtk_container_add(
			GTK_CONTAINER(mod->menu_window), mod->menu_button);

		gtk_widget_show_all(mod->menu_window);
		g_signal_connect(mod->menu_window, "destroy",
					G_CALLBACK(menu_on_quit), mod);
	}

	if (mod->use_status_icon && !indicator_new(mod))
	{
		mod->status_icon = NULL;
		mod->status_icon =
			gtk_status_icon_new_from_icon_name("call-start");

		if (!gtk_status_icon_get_visible(mod->status_icon)) {
			info("gtk status icon is not supported. ");
			info("Disable gtk_use_status_icon in the settings\n");
			module_close();
			return 1;
		}

		gtk_status_icon_set_tooltip_text(
			mod->status_icon, "baresip");

		g_signal_connect(G_OBJECT(mod->status_icon),
				"button_press_event",
				G_CALLBACK(status_icon_on_button_press), mod);
		gtk_status_icon_set_visible(mod->status_icon, TRUE);
	}

	mod->contacts_inited = false;
	mod->dial_dialog = NULL;
	mod->call_windows = NULL;
	mod->incoming_call_menus = NULL;
	mod->call_history_length = 0;

	/* App menu */
	mod->app_menu = gtk_menu_new();
	app_menu = GTK_MENU_SHELL(mod->app_menu);

	/* Account submenu */
	mod->accounts_menu = gtk_menu_new();
	mod->accounts_menu_group = NULL;
	item = gtk_menu_item_new_with_mnemonic("_Account");
	gtk_menu_shell_append(app_menu, item);
	gtk_menu_item_set_submenu(GTK_MENU_ITEM(item),
			mod->accounts_menu);

	/* Add accounts to submenu */
	for (le = list_head(uag_list()); le; le = le->next) {
		struct ua *ua = le->data;
		accounts_menu_add_item(mod, ua);
	}

	/* Status submenu */
	mod->status_menu = gtk_menu_new();
	item = gtk_menu_item_new_with_mnemonic("_Status");
	gtk_menu_shell_append(GTK_MENU_SHELL(app_menu), item);
	gtk_menu_item_set_submenu(GTK_MENU_ITEM(item), mod->status_menu);

	/* Open */
	item = gtk_radio_menu_item_new_with_label(NULL, "Open");
	g_object_set_data(G_OBJECT(item), "presence",
			GINT_TO_POINTER(PRESENCE_OPEN));
	g_signal_connect(item, "activate",
			G_CALLBACK(menu_on_presence_set), mod);
	gtk_menu_shell_append(GTK_MENU_SHELL(mod->status_menu), item);
	gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), TRUE);

	/* Closed */
	item = gtk_radio_menu_item_new_with_label_from_widget(
			GTK_RADIO_MENU_ITEM(item), "Closed");
	g_object_set_data(G_OBJECT(item), "presence",
			GINT_TO_POINTER(PRESENCE_CLOSED));
	g_signal_connect(item, "activate",
			G_CALLBACK(menu_on_presence_set), mod);
	gtk_menu_shell_append(GTK_MENU_SHELL(mod->status_menu), item);

	gtk_menu_shell_append(app_menu, gtk_separator_menu_item_new());

	/* Dial */
	item = gtk_menu_item_new_with_mnemonic("_Dial...");
	gtk_menu_shell_append(app_menu, item);
	g_signal_connect(G_OBJECT(item), "activate",
			G_CALLBACK(menu_on_dial), mod);

	/* Dial contact */
	mod->contacts_menu = gtk_menu_new();
	item = gtk_menu_item_new_with_mnemonic("Dial _contact");
	gtk_menu_shell_append(app_menu, item);
	gtk_menu_item_set_submenu(GTK_MENU_ITEM(item),
			mod->contacts_menu);

	/* Caller history */
	mod->history_menu = gtk_menu_new();
	item = gtk_menu_item_new_with_mnemonic("Call _history");
	gtk_menu_shell_append(app_menu, item);
	gtk_menu_item_set_submenu(GTK_MENU_ITEM(item),
			mod->history_menu);

	gtk_menu_shell_append(app_menu, gtk_separator_menu_item_new());

	theme = gtk_icon_theme_get_default();
	mod->icon_call_incoming = gtk_icon_theme_has_icon(theme,
						"call-incoming-symbolic");
	mod->icon_call_outgoing = gtk_icon_theme_has_icon(theme,
						"call-outgoing-symbolic");
	mod->icon_call_missed = gtk_icon_theme_has_icon(theme,
						"call-missed-symbolic");

	/* About */
	item = gtk_menu_item_new_with_mnemonic("A_bout");
	g_signal_connect(G_OBJECT(item), "activate",
			G_CALLBACK(menu_on_about), mod);
	gtk_menu_shell_append(app_menu, item);

	gtk_menu_shell_append(app_menu, gtk_separator_menu_item_new());

	/* Quit */
	item = gtk_menu_item_new_with_mnemonic("_Quit");
	g_signal_connect(G_OBJECT(item), "activate",
			G_CALLBACK(menu_on_quit), mod);
	gtk_menu_shell_append(app_menu, item);

	g_action_map_add_action_entries(G_ACTION_MAP(mod->app),
			app_entries, G_N_ELEMENTS(app_entries), mod);

#ifdef USE_APPINDICATOR
	if (mod->indicator)
		indicator_init(mod);
#endif

	info("gtk_menu starting\n");

	bevent_register(event_handler, mod);
	mod->run = true;
	gtk_main();
	mod->run = false;
	bevent_unregister(event_handler);

	mod->dial_dialog = mem_deref(mod->dial_dialog);

	/* gtk_main() returns with the GDK lock held */
	gdk_threads_leave();

	return 0;
}


static void vu_enc_destructor(void *arg)
{
	struct vumeter_enc *st = arg;

	list_unlink(&st->af.le);
}


static void vu_dec_destructor(void *arg)
{
	struct vumeter_dec *st = arg;

	list_unlink(&st->af.le);
}


static int16_t calc_avg_s16(const int16_t *sampv, size_t sampc)
{
	int32_t v = 0;
	size_t i;

	if (!sampv || !sampc)
		return 0;

	for (i=0; i<sampc; i++)
		v += abs(sampv[i]);

	return v/sampc;
}


static int vu_encode_update(struct aufilt_enc_st **stp, void **ctx,
				const struct aufilt *af,
				struct aufilt_prm *prm,
				const struct audio *au)
{
	struct vumeter_enc *st;
	struct call_window *win;
	(void)ctx;
	(void)prm;

	if (!stp || !af)
		return EINVAL;

	if (*stp)
		return 0;

	if (prm->fmt != AUFMT_S16LE) {
		warning("vumeter: unsupported sample format (%s)\n",
			aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), vu_enc_destructor);
	if (!st)
		return ENOMEM;

	gdk_threads_enter();
	win = find_call_window_for_audio(&mod_obj, au);
	if (win) {
		call_window_set_vu_enc(win, st);
	}
	else {
		if (mod_obj.vu_pending.au != au)
			vu_pending_clear(&mod_obj);
		mod_obj.vu_pending.au = au;
		mem_deref(mod_obj.vu_pending.enc);
		mod_obj.vu_pending.enc = mem_ref(st);
	}
	gdk_threads_leave();

	*stp = (struct aufilt_enc_st *)st;

	return 0;
}


static int vu_decode_update(struct aufilt_dec_st **stp,
				void **ctx,
				const struct aufilt *af,
				struct aufilt_prm *prm,
				const struct audio *au)
{
	struct vumeter_dec *st;
	struct call_window *win;
	(void)ctx;
	(void)prm;

	if (!stp || !af)
		return EINVAL;

	if (*stp)
		return 0;

	if (prm->fmt != AUFMT_S16LE) {
		warning("vumeter: unsupported sample format (%s)\n",
			aufmt_name(prm->fmt));
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), vu_dec_destructor);
	if (!st)
		return ENOMEM;

	gdk_threads_enter();
	win = find_call_window_for_audio(&mod_obj, au);
	if (win) {
		call_window_set_vu_dec(win, st);
	}
	else {
		if (mod_obj.vu_pending.au != au)
			vu_pending_clear(&mod_obj);
		mod_obj.vu_pending.au = au;
		mem_deref(mod_obj.vu_pending.dec);
		mod_obj.vu_pending.dec = mem_ref(st);
	}
	gdk_threads_leave();

	*stp = (struct aufilt_dec_st *)st;

	return 0;
}


static int vu_encode(struct aufilt_enc_st *st, struct auframe *af)
{
	struct vumeter_enc *vu = (struct vumeter_enc *)st;

	vu->avg_rec = calc_avg_s16(af->sampv, af->sampc);
	vu->started = true;

	return 0;
}


static int vu_decode(struct aufilt_dec_st *st, struct auframe *af)
{
	struct vumeter_dec *vu = (struct vumeter_dec *)st;

	vu->avg_play = calc_avg_s16(af->sampv, af->sampc);
	vu->started = true;

	return 0;
}


static struct aufilt vumeter = {
	.name    = "gtk_vumeter",
	.encupdh = vu_encode_update,
	.ench    = vu_encode,
	.decupdh = vu_decode_update,
	.dech    = vu_decode
};


static int module_init(void)
{
	char tray_icon[16];
	int err;

	mod_obj.clean_number = false;
	mod_obj.use_status_icon = false;
	mod_obj.use_window = true;

	conf_get_bool(conf_cur(),
		"gtk_clean_number", &mod_obj.clean_number);
	conf_get_bool(conf_cur(),
		"gtk_use_status_icon", &mod_obj.use_status_icon);
	conf_get_bool(conf_cur(),
		"gtk_use_window", &mod_obj.use_window);

	mod_obj.tray_icon = GTK_TRAY_AUTO;
	if (0 == conf_get_str(conf_cur(), "gtk_tray_icon",
			      tray_icon, sizeof(tray_icon))) {
		if (0 == str_casecmp(tray_icon, "sni"))
			mod_obj.tray_icon = GTK_TRAY_SNI;
		else if (0 == str_casecmp(tray_icon, "xembed"))
			mod_obj.tray_icon = GTK_TRAY_XEMBED;
		else if (0 != str_casecmp(tray_icon, "auto"))
			warning("gtk: gtk_tray_icon: unknown value '%s', "
				"using auto\n", tray_icon);
	}
#ifndef USE_APPINDICATOR
	if (mod_obj.tray_icon == GTK_TRAY_SNI)
		warning("gtk: gtk_tray_icon sni: built without "
			"AppIndicator, using xembed\n");
#endif

	err = mqueue_alloc(&mod_obj.mq, mqueue_handler, &mod_obj);
	if (err)
		return err;

	aufilt_register(baresip_aufiltl(), &vumeter);

#ifdef USE_NOTIFICATIONS
	err = message_listen(baresip_message(),
				message_handler, &mod_obj);
	if (err) {
		warning("gtk: message_init failed (%m)\n", err);
		return err;
	}
#endif

	/* start the thread last */
	err = thread_create_name(&mod_obj.thread, "gtk", gtk_thread,
				&mod_obj);
	if (err)
		return err;

	return 0;
}


static int module_close(void)
{
	GSList *wins, *w;

	if (mod_obj.run) {
		gdk_threads_enter();
		gtk_main_quit();
		gdk_threads_leave();
	}
	if (mod_obj.thread)
		thrd_join(mod_obj.thread, NULL);

	/* Call windows not closed by the user. Freed here in the main
	 * thread, like on MQ_CLOSE, as they own a mqueue. */
	wins = mod_obj.call_windows;
	mod_obj.call_windows = NULL;
	for (w = wins; w; w = w->next)
		mem_deref(w->data);
	g_slist_free(wins);

	mod_obj.mq = mem_deref(mod_obj.mq);
	aufilt_unregister(&vumeter);
	vu_pending_clear(&mod_obj);
	message_unlisten(baresip_message(), message_handler);

#ifdef USE_LIBNOTIFY
	if (notify_is_initted())
		notify_uninit();
#endif

	g_slist_free(mod_obj.accounts_menu_group);
	g_slist_free(mod_obj.incoming_call_menus);

	bevent_unregister(event_handler);

	return 0;
}


EXPORT_SYM const struct mod_export DECL_EXPORTS(gtk) = {
	"gtk",
	"application",
	module_init,
	module_close,
};
