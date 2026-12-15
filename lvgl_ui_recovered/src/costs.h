#ifndef TOON_COSTS_H
#define TOON_COSTS_H
/*
 * costs: energiekosten per dag (eigen uitbreiding, niet in FreeToon).
 *
 * Vandaag komt uit de tellers van nu (energy_elec_today_kwh,
 * energy_gas_today_m3). De dagen ervoor rekent een werkdraad uit de
 * meterhistorie (hist_delta op "5yrhours", per lokale kalenderdag), zodat
 * de UI-draad nooit op het netwerk wacht.
 *
 * Prijs: bij een dynamisch contract het verbruiksgewogen dagtarief
 * (energy_prices.h, all-in), anders de vaste tarieven uit de statistieken
 * (settings.rate_elec_kwh / rate_gas_m3). Alleen afname telt; teruglevering
 * wordt niet verrekend.
 *
 * "Normaal" is het gemiddelde van de 14 dagen voor gisteren (dagen zonder
 * meting tellen niet mee; minstens 4 nodig). Is gisteren duidelijk duurder
 * (settings.cost_alert_pct procent en minstens 50 cent), dan verschijnt de
 * volgende ochtend een grote melding (notify_ext), één keer per dag.
 */

#define COSTS_HIST_DAYS 15        /* gisteren + 14 dagen ervoor */
#define COSTS_NORMAL_MIN_DAYS 4

typedef struct {
    int    ok;                    /* 1 = er is een meting voor deze dag */
    double elec_kwh, gas_m3;      /* afname; < 0 = onbekend */
    double elec_eur, gas_eur, total_eur;
} cost_day_t;

/* Eén keer op de LVGL-draad (ui_init): start de timer en de werkdraad. */
void costs_init(void);

/* Kosten van vandaag tot nu. 1 = bekend. */
int  costs_today(cost_day_t * out);
/* Kosten van `ago` dagen geleden (1 = gisteren .. COSTS_HIST_DAYS). 1 = bekend. */
int  costs_day(int ago, cost_day_t * out);
/* Gemiddelde dag van dag 2..COSTS_HIST_DAYS. 1 = genoeg dagen; *ndays = gebruikt. */
int  costs_normal(cost_day_t * out, int * ndays);

/* Gaat vandaag duurder dan normaal? Meer dan een hele normale dag, of
 * (na 6:00) boven het normale tempo tot nu toe plus de drempel. */
int  costs_today_high(const cost_day_t * today);

/* Pure regel: moet er gewaarschuwd worden? pct = drempel in
 * procent (0 = uit). *over_pct krijgt hoeveel procent boven normaal. */
int  costs_judge(double yday_eur, double normal_eur, int pct, double * over_pct);

/* "€ 1,23" (of "€ 1.23" in het Engels) in buf. */
void costs_fmt_eur(char * buf, int n, double eur);

/* Simulator: vaste dagen in plaats van de historie (SIM_COSTS). */
void costs_sim_set(int ago, double elec_kwh, double gas_m3);
void costs_sim_today(double elec_kwh, double gas_m3);
/* Controleer nu meteen (sim, en na een wijziging van de drempel). */
void costs_check_now(void);

#endif
