/* costs.c - zie costs.h. */
#include "costs.h"
#include "settings.h"
#include "i18n.h"
#include "energy.h"
#include "energy_prices.h"
#include "hist.h"
#include "notify.h"
#include "notify_ext.h"
#include "lvgl/lvgl.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MAX_DAY_KWH 300.0         /* meer op één dag = een sprong in de meter */
#define MAX_DAY_M3  100.0
#define REFRESH_S   (30 * 60)

typedef struct {
    int    ok;
    long   start;                 /* lokale middernacht */
    double kwh, m3;               /* < 0 = onbekend */
} raw_day_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static raw_day_t g_days[COSTS_HIST_DAYS + 1];   /* [1] = gisteren */
static int    g_day_code = -1;    /* de dag waarvoor g_days geldt */
static long   g_last_run = 0;
static int    g_busy = 0;
static int    g_sim = 0;
static double g_sim_kwh = -1, g_sim_m3 = -1;   /* sim: vandaag */

static int day_code(time_t t) {
    struct tm lt;
    localtime_r(&t, &lt);
    return (lt.tm_year + 1900) * 1000 + lt.tm_yday;
}

/* Lokale middernacht van `ago` dagen geleden. */
static long midnight_ago(time_t now, int ago) {
    struct tm lt;
    localtime_r(&now, &lt);
    lt.tm_hour = 0; lt.tm_min = 0; lt.tm_sec = 0;
    lt.tm_mday -= ago;
    lt.tm_isdst = -1;
    return (long)mktime(&lt);
}

/* ---- prijzen (UI-draad) ---------------------------------------------- */

/* De UTC-dag die de prijslaag gebruikt voor een lokale dag: die van 12:00. */
static long utc_day(long local_midnight) { return (local_midnight + 12 * 3600) / 86400; }

static double price(int com, long local_midnight, int today) {
    double fixed = com == EP_GAS ? settings.rate_gas_m3 : settings.rate_elec_kwh;
    if (!ep_dynamic(com)) return fixed;
    double mk;
    int kind = com == EP_GAS ? EP_K_GAS : EP_K_ELEC;
    if (ep_day_market(kind, utc_day(local_midnight), &mk)) return ep_allin(com, mk);
    if (today && ep_market_at(com, (long)time(NULL), &mk)) return ep_allin(com, mk);
    return fixed;
}

static void fill(cost_day_t * o, double kwh, double m3, long start, int today) {
    memset(o, 0, sizeof *o);
    o->elec_kwh = kwh;
    o->gas_m3 = m3;
    o->elec_eur = kwh > 0 ? kwh * price(EP_ELEC, start, today) : 0;
    o->gas_eur  = m3  > 0 ? m3  * price(EP_GAS,  start, today) : 0;
    o->total_eur = o->elec_eur + o->gas_eur;
    o->ok = kwh >= 0 || m3 >= 0;
}

int costs_today(cost_day_t * out) {
    time_t now = time(NULL);
    double kwh = g_sim_kwh >= 0 ? g_sim_kwh : energy_elec_today_kwh();
    double m3  = g_sim_m3 >= 0 ? g_sim_m3 : energy_gas_today_m3();
    fill(out, kwh, m3, midnight_ago(now, 0), 1);
    return out->ok;
}

int costs_day(int ago, cost_day_t * out) {
    memset(out, 0, sizeof *out);
    if (ago < 1 || ago > COSTS_HIST_DAYS) return 0;
    pthread_mutex_lock(&g_mtx);
    raw_day_t d = g_days[ago];
    int fresh = g_day_code == day_code(time(NULL));
    pthread_mutex_unlock(&g_mtx);
    if (!fresh || !d.ok) return 0;
    fill(out, d.kwh, d.m3, d.start, 0);
    return out->ok;
}

int costs_normal(cost_day_t * out, int * ndays) {
    memset(out, 0, sizeof *out);
    int n = 0;
    for (int ago = 2; ago <= COSTS_HIST_DAYS; ago++) {
        cost_day_t d;
        if (!costs_day(ago, &d)) continue;
        out->elec_kwh += d.elec_kwh > 0 ? d.elec_kwh : 0;
        out->gas_m3   += d.gas_m3 > 0 ? d.gas_m3 : 0;
        out->elec_eur += d.elec_eur;
        out->gas_eur  += d.gas_eur;
        n++;
    }
    if (ndays) *ndays = n;
    if (n == 0) return 0;
    out->elec_kwh /= n; out->gas_m3 /= n;
    out->elec_eur /= n; out->gas_eur /= n;
    out->total_eur = out->elec_eur + out->gas_eur;
    out->ok = 1;
    return n >= COSTS_NORMAL_MIN_DAYS;
}

int costs_today_high(const cost_day_t * t) {
    cost_day_t n;
    if (!t || !t->ok || !costs_normal(&n, NULL) || n.total_eur < 0.50) return 0;
    if (t->total_eur > n.total_eur) return 1;          /* nu al meer dan een hele normale dag */
    time_t now = time(NULL);
    double frac = (double)((long)now - midnight_ago(now, 0)) / 86400.0;
    if (frac < 0.25) return 0;                         /* voor 6 uur zegt het tempo nog weinig */
    double expect = n.total_eur * frac;
    int pct = settings.cost_alert_pct > 0 ? settings.cost_alert_pct : 25;
    return t->total_eur > expect * (1.0 + pct / 100.0) && t->total_eur - expect >= 0.25;
}

int costs_judge(double yday_eur, double normal_eur, int pct, double * over_pct) {
    if (over_pct) *over_pct = 0;
    if (pct <= 0 || normal_eur < 0.50 || yday_eur <= 0) return 0;
    double over = (yday_eur / normal_eur - 1.0) * 100.0;
    if (over_pct) *over_pct = over;
    return over >= pct && yday_eur - normal_eur >= 0.50;
}

void costs_fmt_eur(char * buf, int n, double eur) {
    snprintf(buf, (size_t)n, "€ %.2f", eur);
    if (settings.language != LANG_EN) { char * d = strchr(buf, '.'); if (d) *d = ','; }
}

/* ---- historie (werkdraad) -------------------------------------------- */

static double counter_delta(const char * series, long from, long to) {
    double d = 0, latest = 0;
    int r = hist_delta(series, "5yrhours", from, to, &d, &latest, 0);
    return r > 0 ? d : -1;
}

static void * worker(void * arg) {
    (void)arg;
    time_t now = time(NULL);
    int code = day_code(now);
    raw_day_t days[COSTS_HIST_DAYS + 1];
    memset(days, 0, sizeof days);
    int got = 0;
    for (int ago = 1; ago <= COSTS_HIST_DAYS; ago++) {
        long from = midnight_ago(now, ago), to = midnight_ago(now, ago - 1);
        double nt = counter_delta("elec_quantity_nt", from, to);
        double lt = counter_delta("elec_quantity_lt", from, to);
        double gl = counter_delta("gas_quantity", from, to);
        double kwh = (nt < 0 && lt < 0) ? -1 : ((nt > 0 ? nt : 0) + (lt > 0 ? lt : 0)) / 1000.0;
        if (kwh < 0) {                       /* meter met één teller */
            double one = counter_delta("elec_quantity", from, to);
            if (one >= 0) kwh = one / 1000.0;
        }
        double m3  = gl < 0 ? -1 : gl / 1000.0;
        if (kwh > MAX_DAY_KWH) kwh = -1;
        if (m3 > MAX_DAY_M3) m3 = -1;
        days[ago].start = from;
        days[ago].kwh = kwh;
        days[ago].m3 = m3;
        days[ago].ok = kwh >= 0 || m3 >= 0;
        got += days[ago].ok;
    }
    pthread_mutex_lock(&g_mtx);
    if (!g_sim) {
        memcpy(g_days, days, sizeof days);
        g_day_code = code;
    }
    g_busy = 0;
    /* historie nog niet bereikbaar (net opgestart): over 5 minuten opnieuw */
    if (got == 0) g_last_run = (long)time(NULL) - REFRESH_S + 300;
    pthread_mutex_unlock(&g_mtx);
    fprintf(stderr, "[kosten] historie bijgewerkt: %d van %d dagen\n", got, COSTS_HIST_DAYS);
    return NULL;
}

static void start_worker(void) {
    time_t now = time(NULL);
    pthread_mutex_lock(&g_mtx);
    int stale = g_day_code != day_code(now) || (long)now - g_last_run >= REFRESH_S;
    if (g_sim || g_busy || !stale || (long)now - g_last_run < 120) {
        pthread_mutex_unlock(&g_mtx);
        return;
    }
    g_busy = 1;
    g_last_run = (long)now;
    pthread_mutex_unlock(&g_mtx);
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) == 0) pthread_detach(t);
    else { pthread_mutex_lock(&g_mtx); g_busy = 0; pthread_mutex_unlock(&g_mtx); }
}

void costs_sim_today(double kwh, double m3) { g_sim_kwh = kwh; g_sim_m3 = m3; }

void costs_sim_set(int ago, double kwh, double m3) {
    if (ago < 1 || ago > COSTS_HIST_DAYS) return;
    time_t now = time(NULL);
    pthread_mutex_lock(&g_mtx);
    g_sim = 1;
    g_day_code = day_code(now);
    g_days[ago].start = midnight_ago(now, ago);
    g_days[ago].kwh = kwh;
    g_days[ago].m3 = m3;
    g_days[ago].ok = 1;
    pthread_mutex_unlock(&g_mtx);
}

/* ---- waarschuwing (UI-draad) ----------------------------------------- */

static void request_prices(void) {
    if (!ep_dynamic_any()) return;
    time_t now = time(NULL);
    long d0 = utc_day(midnight_ago(now, COSTS_HIST_DAYS)), d1 = utc_day(midnight_ago(now, 0));
    if (ep_dynamic(EP_ELEC)) ep_request_days(EP_K_ELEC, "elec_quantity_nt", "elec_quantity_lt", d0, d1);
    if (ep_dynamic(EP_GAS))  ep_request_days(EP_K_GAS, "gas_quantity", NULL, d0, d1);
}

/* Bedrag zonder euroteken (dat staat niet in het lettertype van de melding). */
static void fmt_num(char * b, int n, double v) {
    snprintf(b, (size_t)n, "%.2f", v);
    if (settings.language != LANG_EN) { char * d = strchr(b, '.'); if (d) *d = ','; }
}

static void pct_part(char * b, int n, const char * what, double v, double norm) {
    char ev[24];
    fmt_num(ev, sizeof ev, v);
    if (norm >= 0.05) snprintf(b, (size_t)n, "%s %s (%+.0f%%)", what, ev, (v / norm - 1.0) * 100.0);
    else              snprintf(b, (size_t)n, "%s %s", what, ev);
}

static void check(int force) {
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    int today = day_code(now);
    if (settings.cost_alert_pct <= 0) return;
    if (!force && settings.cost_alert_day == today) return;   /* vandaag al beoordeeld */
    if (!force && lt.tm_hour < 7) return;                     /* niet midden in de nacht */
    /* een dynamisch contract: even wachten tot de dagprijzen er zijn */
    if (!force && ep_dynamic_any() && ep_busy() && lt.tm_hour < 10) return;

    cost_day_t y, norm;
    int n = 0;
    if (!costs_day(1, &y)) return;
    if (!costs_normal(&norm, &n)) {
        if (n > 0 || lt.tm_hour >= 12) { settings.cost_alert_day = today; settings_save(); }
        return;
    }
    double over = 0;
    int alert = costs_judge(y.total_eur, norm.total_eur, settings.cost_alert_pct, &over);
    fprintf(stderr, "[kosten] gisteren %.2f, normaal %.2f (%d dagen): %+.0f%%%s\n",
            y.total_eur, norm.total_eur, n, over, alert ? " -> melding" : "");
    settings.cost_alert_day = today;
    settings_save();
    if (!alert) return;

    char ey[24], en[24], le[64], lg[64], text[400];
    fmt_num(ey, sizeof ey, y.total_eur);
    fmt_num(en, sizeof en, norm.total_eur);
    pct_part(le, sizeof le, tr("Stroom", "Electricity"), y.elec_eur, norm.elec_eur);
    pct_part(lg, sizeof lg, tr("gas", "gas"), y.gas_eur, norm.gas_eur);
    snprintf(text, sizeof text,
             tr("Energie kostte gisteren %s euro: %.0f%% meer dan normaal (%s euro per dag).\n%s, %s.",
                "Energy cost %s euros yesterday: %.0f%% more than normal (%s euros a day).\n%s, %s."),
             ey, over, en, le, lg);
    const char * title = tr("Gisteren duurder dan normaal", "Yesterday cost more than usual");
    int r = notify_ext_post_own(title, text, "normal", "energy", tr("Kosten", "Costs"), "kosten_gisteren");
    /* lukt de grote kaart niet (te veel meldingen): dan in elk geval in de inbox */
    if (r != NOTIFY_OK) notify_show("system", "kosten_gisteren", title);
}

void costs_check_now(void) { check(1); }

static void tick_cb(lv_timer_t * t) {
    (void)t;
    start_worker();
    request_prices();
    check(0);
}

void costs_init(void) {
    static lv_timer_t * t;
    if (t) return;
    t = lv_timer_create(tick_cb, 60 * 1000, NULL);
    start_worker();
}
