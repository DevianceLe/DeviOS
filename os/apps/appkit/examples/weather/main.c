/* Weather: the weather in a city now and for the next days, from open-meteo.com (free, no key).  Needs the internet: ask_internet. */
#include "app.h"

enum { CITY = 1, SHOW, PLACE, FORECAST, AGAIN, W = 440, H = 330, DAYS = 5 };

static ui_window *win;
static ui_widget *field, *canvas;
static char city[80], place[100], message[200];
static struct { double degrees, wind; int code, day; } now;
static struct { char name[16]; int code, high, low; } days[DAYS];
static int known;  /* the forecast is there */

static void say(const char *text)
{
    snprintf(message, sizeof message, "%s", text);
    ui_canvas_invalidate(canvas, 0, 0, -1, -1);
}

static void ask_place(void)  /* where is the city? */
{
    char name[240], url[400];
    snprintf(url, sizeof url, "https://geocoding-api.open-meteo.com/v1/search?count=1&name=%s", app_url(name, sizeof name, city));
    app_fetch(win, url, PLACE);
    if (!known) say("One moment ...");
}

static void ask_forecast(const char *json)
{
    char url[400], name[60], country[40];
    if (!app_json_count(json, "results")) { known = 0; say("There is no city with this name."); return; }
    app_set_text("city", city);  /* for the next start */
    app_json(json, "results[0].name", name, sizeof name);
    app_json(json, "results[0].country", country, sizeof country);
    snprintf(place, sizeof place, "%s, %s", name, country);
    snprintf(url, sizeof url, "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto&forecast_days=%d"
             "&current=temperature_2m,weather_code,wind_speed_10m,is_day&daily=weather_code,temperature_2m_max,temperature_2m_min",
             app_json_num(json, "results[0].latitude", 0), app_json_num(json, "results[0].longitude", 0), DAYS);
    app_fetch(win, url, FORECAST);  /* Fahrenheit and miles: add &temperature_unit=fahrenheit&wind_speed_unit=mph */
}

static void read_forecast(const char *json)
{
    now.degrees = app_json_num(json, "current.temperature_2m", 0);
    now.wind = app_json_num(json, "current.wind_speed_10m", 0);
    now.code = (int)app_json_num(json, "current.weather_code", 0);
    now.day = (int)app_json_num(json, "current.is_day", 1);
    for (int i = 0; i < DAYS; i++) {
        char path[60], date[20];
        struct tm t = { 0 };
        snprintf(path, sizeof path, "daily.time[%d]", i);
        app_json(json, path, date, sizeof date);
        sscanf(date, "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday);
        t.tm_year -= 1900;
        t.tm_mon -= 1;
        t.tm_hour = 12;
        mktime(&t);  /* finds the day of the week */
        strftime(days[i].name, sizeof days[i].name, i ? "%a" : "Today", &t);
        snprintf(path, sizeof path, "daily.weather_code[%d]", i);
        days[i].code = (int)app_json_num(json, path, 0);
        snprintf(path, sizeof path, "daily.temperature_2m_max[%d]", i);
        days[i].high = (int)round(app_json_num(json, path, 0));
        snprintf(path, sizeof path, "daily.temperature_2m_min[%d]", i);
        days[i].low = (int)round(app_json_num(json, path, 0));
    }
    known = 1;
    say("");
}

static const char *sky_name(int code)  /* the weather service's numbers */
{
    return code == 0 ? "Clear" : code <= 2 ? "Partly cloudy" : code == 3 ? "Cloudy" : code <= 48 ? "Fog" : code <= 57 ? "Drizzle" :
           code <= 67 ? "Rain" : code <= 77 ? "Snow" : code <= 82 ? "Showers" : code <= 86 ? "Snow showers" : "Thunderstorm";
}

static void draw_sky(ui_gc *g, int x, int y, int s, int code, int day)  /* s: its width and height */
{
    ui_color sun = day ? UI_HEX(0xF2B632) : UI_HEX(0xB9C6E8), cloud = UI_HEX(0x9DB2BF), rain = UI_HEX(0x3C8FD8);
    if (code <= 2) {
        int c = code ? s * 3 / 8 : s / 2;
        app_circle(g, x + c, y + c, s / 5, sun);
        for (int i = 0; day && i < 8; i++) {
            double a = i * M_PI / 4;
            app_line(g, x + c + (int)(cos(a) * s * 0.28), y + c + (int)(sin(a) * s * 0.28),
                     x + c + (int)(cos(a) * s * 0.36), y + c + (int)(sin(a) * s * 0.36), s / 24 + 1, sun);
        }
    }
    if (code == 0) return;
    if (code == 45 || code == 48) {
        for (int i = 0; i < 4; i++) app_line(g, x + s / 6 + i % 2 * s / 10, y + s * (i + 2) / 7, x + s * 3 / 4 + i % 2 * s / 10, y + s * (i + 2) / 7, s / 16 + 1, cloud);
        return;
    }
    app_circle(g, x + s * 5 / 16, y + s * 9 / 16, s / 7, cloud);
    app_circle(g, x + s / 2, y + s * 7 / 16, s / 5, cloud);
    app_circle(g, x + s * 11 / 16, y + s * 9 / 16, s / 7, cloud);
    ui_fill(g, x + s * 5 / 16, y + s / 2, s * 6 / 16, s * 9 / 16 + s / 7 - s / 2, cloud);
    int snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    for (int i = 0; code >= 51 && i < 3; i++) {
        int dx = x + s * (5 + 3 * i) / 16, dy = y + s * 13 / 16;
        if (snow) app_circle(g, dx, dy + i % 2 * s / 12, s / 24 + 1, ui_color_of(UI_C_TEXT));
        else app_line(g, dx, dy, dx - s / 16, dy + s / 8, s / 24 + 1, code >= 95 && i == 1 ? sun : rain);
    }
}

static int canvas_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_PAINT) return 0;
    ui_gc *g = ev->paint.gc;
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char line[120];
    ui_fill(g, 0, 0, W, H, ui_color_of(UI_C_WINDOW));
    ui_fill_round(g, 16, 0, W - 32, 190, 12, ui_color_of(UI_C_SURFACE));
    if (!known) { app_text_in(g, 24, 0, W - 48, 190, message, 16, text); return 1; }
    app_text_in(g, 24, 8, W - 48, 30, place, 18, text);
    draw_sky(g, 44, 42, 110, now.code, now.day);
    snprintf(line, sizeof line, "%.0f°", now.degrees);
    app_text_in(g, 180, 40, 220, 90, line, 72, text);
    snprintf(line, sizeof line, "%s, wind %.0f km/h", sky_name(now.code), now.wind);
    app_text_in(g, 24, 150, W - 48, 30, line, 17, dim);
    for (int i = 0; i < DAYS; i++) {
        int x = 16 + i * 83;
        ui_fill_round(g, x, 202, 76, 116, 10, ui_color_of(UI_C_SURFACE));
        app_text_in(g, x, 208, 76, 22, days[i].name, 15, text);
        draw_sky(g, x + 14, 228, 48, days[i].code, 1);
        snprintf(line, sizeof line, "%d°", days[i].high);
        app_text_in(g, x, 276, 76, 20, line, 17, text);
        snprintf(line, sizeof line, "%d°", days[i].low);
        app_text_in(g, x, 296, 76, 18, line, 14, dim);
    }
    return 1;
}

static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_TIMER) { ask_place(); return 1; }
    if (ev->type != UI_EV_COMMAND) return 0;
    if (ev->command.id == SHOW) {
        char typed[80];
        ui_widget_text(field, typed, sizeof typed);
        if (typed[0]) snprintf(city, sizeof city, "%s", typed);
        ui_widget_set_text(field, "");
        ui_widget_focus(field);
        ask_place();
        return 1;
    }
    if (ev->command.id != PLACE && ev->command.id != FORECAST) return 0;
    if (ev->command.value < 0) { known = 0; say(app_fetch_why()); }  /* no internet, or no answer: the owner reads why */
    else if (ev->command.id == PLACE) ask_forecast(app_fetched());
    else read_forecast(app_fetched());
    return 1;
}

int main(void)
{
    win = app_window(W, 62 + H, 0, on_event);
    ui_label(win, 16, 16, 40, 34, "City:", UI_VALIGN_MIDDLE);
    field = ui_textfield(win, 62, 16, 266, 34, "", CITY);
    ui_widget *show = ui_button(win, 338, 16, 86, 34, "Show", SHOW);
    ui_button_set_style(show, UI_BUTTON_DEFAULT);
    canvas = ui_canvas(win, 0, 62, W, H, 0, canvas_event, 0);
    ui_timer_start(win, AGAIN, 30 * 60 * 1000, 1);  /* every half hour */
    snprintf(city, sizeof city, "%s", app_get_text("city", "London"));
    ask_place();
    return ui_run();
}
