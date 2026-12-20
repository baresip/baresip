/**
 * @file gtk/gtk_mod.h GTK+ UI module -- internal API
 *
 * Copyright (C) 2015 Charles E. Lehner
 */

#define CALL_INCOMING  0
#define CALL_OUTGOING  1
#define CALL_MISSED    2
#define CALL_REJECTED  3

struct gtk_mod;
struct call_window;
struct dial_dialog;
struct transfer_dialog;

struct vumeter_enc {
	struct aufilt_enc_st af;  /* inheritance */
	int16_t avg_rec;
	volatile bool started;
};

struct vumeter_dec {
	struct aufilt_dec_st af;  /* inheritance */
	int16_t avg_play;
	volatile bool started;
};

struct attended_transfer_store {
	struct call *attended_call;
	char *uri;
};


/* Main menu */
int gtk_mod_connect(struct gtk_mod *, const char *uri);
int gtk_mod_connect_attended(struct gtk_mod *, const char *uri,
						struct call *attended_call);
int gtk_mod_transfer(struct gtk_mod *, const char *uri,
						struct call *attended_call);
void gtk_mod_call_window_closed(struct gtk_mod *, struct call_window *);

/* Call Window */
struct call_window *call_window_new(struct call *call, struct gtk_mod *mod,
						struct call *attended_call);
void call_window_set_vu_dec(struct call_window *, struct vumeter_dec *);
void call_window_set_vu_enc(struct call_window *, struct vumeter_enc *);
bool call_window_is_for_audio(const struct call_window *,
			      const struct audio *au);
void call_window_transfer(struct call_window *, const char *uri);
void call_window_atttransfer(struct call_window *, const char *uri);
void call_window_closed(struct call_window *, const char *reason);
void call_window_ringing(struct call_window *);
void call_window_progress(struct call_window *);
void call_window_established(struct call_window *);
void call_window_transfer_failed(struct call_window *, const char *reason);
bool call_window_is_for_call(struct call_window *, struct call *);
void call_window_ua_shutdown(struct call_window *, const struct ua *);

/* Dial Dialog */
struct dial_dialog *dial_dialog_alloc(struct gtk_mod *,
					struct call *attended_call);
void dial_dialog_show(struct dial_dialog *);

/* Call transfer dialog */
struct transfer_dialog *transfer_dialog_alloc(struct call_window *);
void transfer_dialog_show(struct transfer_dialog *);
void transfer_dialog_fail(struct transfer_dialog *, const char *reason);

/* URI entry combo box */
GtkWidget *uri_combo_box_new(void);
void uri_combo_box_set_text(GtkComboBox *box, char* str, int length);
const char *uri_combo_box_get_text(GtkComboBox *box);

/* Helper functions */
bool gtk_mod_clean_number(struct gtk_mod *mod);
