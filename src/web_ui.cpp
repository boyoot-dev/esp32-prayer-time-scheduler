#include "web_ui.h"

#include <LittleFS.h>

#include "app_config.h"
#include "clock_sync.h"
#include "event_log.h"
#include "firmware_version.h"
#include "net.h"
#include "network_settings.h"
#include "relay_rules.h"
#include "schedule_manager.h"
#include "thingsboard_link.h"
#include "time_safety.h"

namespace
{
WebServer *webServer = nullptr;
RTC_DS3231 *clockRtc = nullptr;
bool *automationEnabled = nullptr;
File uploadFile;
bool uploadSaved = false;

const char *DAY_NAMES[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
const char *MONTH_NAMES[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
const char *DAY_NAMES_AR[] = {"الأحد", "الاثنين", "الثلاثاء", "الأربعاء", "الخميس", "الجمعة", "السبت"};
const char *MONTH_NAMES_AR[] = {"يناير", "فبراير", "مارس", "أبريل", "مايو", "يونيو", "يوليو", "أغسطس", "سبتمبر", "أكتوبر", "نوفمبر", "ديسمبر"};
const char *PRAYER_NAMES_EN[] = {"Fajr", "Dhuhr", "Asr", "Maghrib", "Isha"};
const char *PRAYER_NAMES_AR[] = {"الفجر", "الظهر", "العصر", "المغرب", "العشاء"};

// Page language, set from the "lang" cookie at the start of each page request (the web
// server handles one request at a time). Arabic unless the visitor chose English.
bool arabic = true;

void detectLanguage()
{
    arabic = webServer->header("Cookie").indexOf("lang=en") < 0;
}

const char *tr(const char *en, const char *ar)
{
    return arabic ? ar : en;
}

String formatDate(const DateTime &now)
{
    int monthIndex = now.month() - 1;
    if (monthIndex < 0 || monthIndex > 11)
        monthIndex = 0;

    if (arabic)
        return String(DAY_NAMES_AR[now.dayOfTheWeek()]) + "، " + String(now.day()) + " " + MONTH_NAMES_AR[monthIndex] + " " + String(now.year());
    return String(DAY_NAMES[now.dayOfTheWeek()]) + ", " + String(now.day()) + " " + MONTH_NAMES[monthIndex] + " " + String(now.year());
}

const char *modeText(RelayMode mode)
{
    switch (mode)
    {
    case RELAY_MODE_MANUAL_ON:
        return tr("MANUAL ON", "تشغيل يدوي");
    case RELAY_MODE_MANUAL_OFF:
        return tr("MANUAL OFF", "إيقاف يدوي");
    default:
        return tr("AUTO", "تلقائي");
    }
}

String escapeHtml(String value)
{
    value.replace("&", "&amp;");
    value.replace("<", "&lt;");
    value.replace(">", "&gt;");
    value.replace("\"", "&quot;");
    value.replace("'", "&#39;");
    return value;
}

bool isAutomationEnabled()
{
    return automationEnabled != nullptr && *automationEnabled;
}

void restoreAllRelaysFromCurrentModes(const DateTime &now)
{
    int currentMinsPastMidnight = (now.hour() * 60) + now.minute();
    bool canUseAutomation = isAutomationEnabled() && schedule.loaded && isRtcTimeSane(now);
    restoreRelayStatesForNow(currentMinsPastMidnight, schedule.prayerMins, now, canUseAutomation);
}

bool isAutomationActive(const DateTime &now)
{
    return isAutomationEnabled() && isRtcTimeSane(now) && schedule.loaded;
}

// The page's own JavaScript adds "ajax=1" to the query string. Those requests get data
// back instead of a 303 redirect, so the page updates in place without reloading.
bool isAjax()
{
    return webServer->hasArg("ajax");
}

// Relay modes, states and rules plus the schedule state. Rules use the compact text form,
// which is only digits and "+-:;", so it needs no JSON escaping.
String statusJson()
{
    char rulesText[RULES_TEXT_MAX];
    String json = "{\"relays\":[";
    for (int r = 0; r < RELAY_COUNT; r++)
    {
        formatRelayRules(r, rulesText, sizeof(rulesText));
        json += String(r ? "," : "") + "{\"mode\":" + String(getRelayMode(r)) + ",\"on\":" + (getRelayState(r) == RELAY_ON_STATE ? "true" : "false") + ",\"rules\":\"" + rulesText + "\"}";
    }
    json += "],\"calendar\":" + String(schedule.loaded ? "true" : "false");
    json += ",\"auto\":" + String(isAutomationActive(currentTime(*clockRtc)) ? "true" : "false");
    json += ",\"prayers\":[";
    for (int i = 0; i < PRAYER_COUNT; i++)
        json += String(i ? "," : "") + "\"" + (schedule.loaded ? formatMinsToTime(schedule.prayerMins[i]) : String("--:--")) + "\"";
    json += "]}";
    return json;
}

void sendStatusJson()
{
    webServer->sendHeader("Cache-Control", "no-cache");
    webServer->send(200, "application/json", statusJson());
}

void saveRulesFromRequest()
{
    clearAllRules();

    for (int r = 0; r < RELAY_COUNT; r++)
    {
        int ruleCounter = 0;
        for (int i = 0; i < MAX_RULES; i++)
        {
            String prefix = "r" + String(r) + "i" + String(i);
            if (webServer->hasArg(prefix + "_p"))
            {
                int pIdx = webServer->arg(prefix + "_p").toInt();
                if (pIdx != -1 && ruleCounter < MAX_RULES)
                {
                    relayRules[r][ruleCounter].prayerIndex = pIdx;
                    relayRules[r][ruleCounter].offsetMins = webServer->arg(prefix + "_o").toInt();
                    relayRules[r][ruleCounter].targetState = webServer->arg(prefix + "_s").toInt() == RELAY_ON_STATE ? RELAY_ON_STATE : RELAY_OFF_STATE;
                    ruleCounter++;
                }
            }
        }
    }

    saveRulesToStorage();
    DateTime now = currentTime(*clockRtc);
    appendEventLog(now, "Automation rules saved (web)");
    restoreAllRelaysFromCurrentModes(now);
    reportRelayRules();
}

// Texts the page's own JavaScript shows, in the page language.
String languageScript()
{
    String js = String("<script>var LANG='") + tr("en", "ar") + "';var T={";
    js += String("relayFail:'") + tr("Relay command failed.", "فشل أمر الريلاي.") + "',";
    js += String("limit:'") + tr("Limit reached.", "تم الوصول للحد الأقصى.") + "',";
    js += String("modes:['") + modeText(RELAY_MODE_AUTO) + "','" + modeText(RELAY_MODE_MANUAL_ON) + "','" + modeText(RELAY_MODE_MANUAL_OFF) + "'],";
    js += String("on:'") + tr("ON", "يعمل") + "',off:'" + tr("OFF", "متوقف") + "',";
    js += String("turnOn:'") + tr("Turn ON", "تشغيل") + "',turnOff:'" + tr("Turn OFF", "إيقاف") + "',";
    js += String("min:'") + tr("min", "دقيقة") + "',";
    js += String("saved:'") + tr("Rules saved.", "تم حفظ القواعد.") + "',";
    js += String("saveFail:'") + tr("Saving failed. Check the connection and try again.", "فشل الحفظ. تحقق من الاتصال وحاول مرة أخرى.") + "',";
    js += String("uploaded:'") + tr("Schedule uploaded.", "تم رفع ملف الجدول.") + "',";
    js += String("noFile:'") + tr("Choose a CSV file first.", "اختر ملف CSV أولاً.") + "',";
    js += String("synced:'") + tr("Synced", "محمّل") + "',missing:'" + tr("Missing file", "الملف غير موجود") + "',";
    js += String("enabled:'") + tr("Enabled", "مفعّل") + "',disabled:'" + tr("Disabled", "متوقف") + "',";
    js += "prayers:[";
    for (int i = 0; i < PRAYER_COUNT; i++)
        js += String(i ? "," : "") + "'" + tr(PRAYER_NAMES_EN[i], PRAYER_NAMES_AR[i]) + "'";
    js += "]};</script>";
    return js;
}

// `back` is the page the language link returns to.
void sendPageHeader(const char *back = "/")
{
    webServer->sendContent(String("<!DOCTYPE html><html lang='") + tr("en", "ar") + "' dir='" + tr("ltr", "rtl") +
                           "'><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width, initial-scale=1.0'><title>" +
                           tr("Prayer Automation Hub", "لوحة مواعيد الصلاة") + "</title>");
    webServer->sendContent(R"raw(
    <style>
        *{box-sizing:border-box} body{margin:0;font-family:Arial,Tahoma,sans-serif;background:#eef2f6;color:#111827;padding:14px;text-align:start} .lang{text-align:end;font-size:14px;font-weight:700} .lang a{color:#2563eb} .log-box{unicode-bidi:plaintext} .clock,.prayer-time{direction:ltr} .app{max-width:560px;margin:0 auto 24px} h1{font-size:29px;line-height:1.08;margin:22px 4px 18px;text-align:center;letter-spacing:0} h2{font-size:21px;margin:0 0 14px} .card{background:#fff;border:1px solid #e7ecf2;border-radius:18px;box-shadow:0 8px 22px rgba(15,23,42,.08);padding:18px;margin:14px 0}.top-card{text-align:center}.date{font-size:15px;font-weight:700;color:#475569;margin-bottom:10px}.clock{font-size:34px;line-height:1;font-weight:800;color:#2563eb}.note{font-size:13px;color:#64748b;margin:8px 0 14px}.status-line{display:flex;justify-content:center;gap:8px;align-items:center;font-size:14px;font-weight:700;margin-top:8px}.status-ok{color:#15803d}.status-bad{color:#dc2626}.prayer-grid{display:grid;grid-template-columns:repeat(5,1fr);gap:8px;margin-top:18px}.prayer-name{font-size:13px;color:#64748b;font-weight:800}.prayer-time{font-size:18px;font-weight:800;margin-top:5px}.upload-row{display:grid;gap:12px}.file-input{width:100%;font-size:15px}.btn{border:0;border-radius:12px;min-height:44px;padding:10px 12px;font-size:14px;font-weight:800;color:#fff;background:#2563eb;cursor:pointer}.btn.active{outline:3px solid rgba(37,99,235,.25)}.btn-secondary{background:#475569}.btn-green{background:#16a34a}.btn-red{background:#e11d48}.btn-light{background:#e2e8f0;color:#0f172a}.relay-head{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:14px}.relay-badges{display:flex;gap:6px;flex-wrap:wrap;justify-content:flex-end}.relay-status{font-size:12px;font-weight:900;border-radius:999px;padding:6px 10px;background:#e2e8f0;color:#475569}.relay-status.on{background:#dcfce7;color:#15803d}.relay-status.off{background:#fee2e2;color:#be123c}.manual-controls{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;margin-bottom:12px}.rules-table,.rules-table tbody{display:block;width:100%}.rule-row{display:grid;grid-template-columns:1fr 86px 1fr 44px;gap:8px;align-items:end;padding:12px 0;border-top:1px solid #eef2f7}.rule-row td{display:block;padding:0}.rule-row select,.rule-row input{width:100%;height:42px;border:1px solid #cbd5e1;border-radius:10px;background:#fff;padding:0 10px;font-size:15px}.offset-wrap{display:flex;align-items:center;gap:6px}.offset-wrap input{min-width:0}.unit{font-size:12px;color:#64748b;font-weight:800}.del-btn{width:42px;height:42px;border:0;border-radius:12px;background:#ef4444;color:#fff;font-size:20px;font-weight:800}.log-box{font-family:Consolas,monospace;font-size:12px;line-height:1.45;white-space:pre-wrap;max-height:260px;overflow:auto;background:#f8fafc;border:1px solid #e2e8f0;border-radius:12px;padding:12px;color:#334155}.field{display:grid;gap:4px;font-size:13px;font-weight:800;color:#475569}.field input{height:42px;border:1px solid #cbd5e1;border-radius:10px;padding:0 10px;font-size:15px}.rules-notice{margin:0 0 12px;padding:10px 12px;border-radius:10px;background:#fef3c7;color:#92400e;font-size:13px;font-weight:700}.save-card{position:sticky;bottom:10px;z-index:2;padding:12px;background:rgba(255,255,255,.94);backdrop-filter:blur(6px)}.btn:disabled{opacity:.55;cursor:wait}.rules-notice .linkish{border:0;background:none;color:#2563eb;font:inherit;text-decoration:underline;cursor:pointer;padding:0}.toast{position:fixed;left:50%;bottom:84px;transform:translateX(-50%);max-width:92vw;z-index:10;background:#15803d;color:#fff;font-size:14px;font-weight:800;padding:12px 16px;border-radius:12px;box-shadow:0 8px 22px rgba(15,23,42,.25);opacity:0;pointer-events:none;transition:opacity .2s}.toast.show{opacity:1}.toast.bad{background:#dc2626}@media(min-width:520px){body{padding:22px}h1{font-size:34px}.card{padding:22px}.clock{font-size:38px}.prayer-time{font-size:20px}.rule-row{grid-template-columns:1fr 100px 1fr 48px}}
    </style>
    <script>
    // A short message at the bottom of the screen.
    function toast(text, bad) {
        var el = document.getElementById('toast');
        if(!el) { alert(text); return; }
        el.textContent = text;
        el.className = 'toast show' + (bad ? ' bad' : '');
        clearTimeout(window.toastTimer);
        window.toastTimer = setTimeout(function() { el.className = 'toast'; }, 4000);
    }
    // Disables `btns` while `promise` runs.
    function busy(btns, promise) {
        btns.forEach(function(b) { if(b) b.disabled = true; });
        return promise.finally(function() { btns.forEach(function(b) { if(b) b.disabled = false; }); });
    }
    function okOrThrow(resp) {
        if(!resp.ok) return resp.text().then(function(t) { throw new Error(t || resp.status); });
        return resp;
    }
    function refreshLog() {
        fetch('/log').then(okOrThrow).then(function(resp) { return resp.text(); }).then(function(text) {
            var box = document.getElementById('eventLog');
            if(!box) return;
            box.textContent = text;
            translateLog();
        }).catch(function() {});
    }
    function setRelayMode(relayIdx, mode) {
        var btns = [0, 1, 2].map(function(m) { return document.getElementById('modeBtn' + relayIdx + '_' + m); });
        busy(btns, fetch('/relay?relay=' + relayIdx + '&mode=' + mode)
            .then(okOrThrow)
            .then(function(resp) { return resp.json(); })
            .then(function(status) { applyStatus(status); refreshLog(); })
            .catch(function() { toast(T.relayFail, true); }));
    }
    function saveRules(e, form) {
        e.preventDefault();
        var body = new URLSearchParams(new FormData(form));
        body.append('save_rules', '1');
        busy([document.getElementById('saveRulesBtn')], fetch('/?ajax=1', { method: 'POST', body: body })
            .then(okOrThrow)
            .then(function(resp) { return resp.json(); })
            .then(function(status) {
                // The table now matches the device; take the device's normalized rules.
                status.relays.forEach(function(relay, i) {
                    window.pageRules[i] = relay.rules;
                    showRules(i, relay.rules);
                    document.getElementById('rulesNotice' + i).hidden = true;
                });
                applyStatus(status);
                refreshLog();
                toast(T.saved);
            })
            .catch(function() { toast(T.saveFail, true); }));
        return false;
    }
    function uploadSchedule(e, form) {
        e.preventDefault();
        var input = form.querySelector('input[type=file]');
        if(!input.files.length) { toast(T.noFile, true); return false; }
        busy([form.querySelector('[type=submit]')], fetch('/upload?ajax=1', { method: 'POST', body: new FormData(form) })
            .then(okOrThrow)
            .then(function(resp) { return resp.json(); })
            .then(function(status) {
                form.reset();
                applyStatus(status);
                refreshLog();
                toast(T.uploaded);
            })
            .catch(function(err) { toast(err.message || T.saveFail, true); }));
        return false;
    }
    // Forms on the settings page: the device answers with a message to show.
    function postForm(e, form) {
        e.preventDefault();
        var body = new URLSearchParams(new FormData(form));
        var submitter = e.submitter || document.activeElement;
        var action = submitter && submitter.form === form && submitter.name ? submitter.value : '';
        if(action) body.append(submitter.name, action);
        busy(Array.prototype.slice.call(form.querySelectorAll('button,[type=submit]')), fetch(form.getAttribute('action') + '?ajax=1', { method: 'POST', body: body })
            .then(function(resp) { return resp.text().then(function(text) { toast(text, !resp.ok); return resp.ok; }); })
            .then(function(ok) {
                if(!ok) return;
                form.querySelectorAll('input[type=password]').forEach(function(p) { p.value = ''; });
                refreshCards();
                // The device asks ThingsBoard in the background; show the answer when it lands.
                if(action === 'check') setTimeout(refreshCards, 6000);
            })
            .catch(function() { toast(T.saveFail, true); }));
        return false;
    }
    // Re-reads this page and swaps in the status cards (not the forms being typed in).
    function refreshCards() {
        fetch(location.pathname).then(okOrThrow).then(function(resp) { return resp.text(); }).then(function(html) {
            var doc = new DOMParser().parseFromString(html, 'text/html');
            document.querySelectorAll('[data-refresh]').forEach(function(el) {
                var fresh = doc.getElementById(el.id);
                if(fresh) el.innerHTML = fresh.innerHTML;
            });
        }).catch(function() {});
    }
    function setStatusText(id, ok, text) {
        var el = document.getElementById(id);
        if(!el) return;
        el.textContent = text;
        el.className = ok ? 'status-ok' : 'status-bad';
    }
    // Modes and states can change from ThingsBoard while this page is open.
    function applyStatus(status) {
        window.serverRules = status.relays.map(function(relay) { return relay.rules; });
        setStatusText('calendarStatus', status.calendar, status.calendar ? T.synced : T.missing);
        setStatusText('autoStatus', status.auto, status.auto ? T.enabled : T.disabled);
        var grid = document.getElementById('prayerGrid');
        if(grid) {
            grid.hidden = !status.calendar;
            status.prayers.forEach(function(time, i) {
                var el = document.getElementById('prayerTime' + i);
                if(el) el.textContent = time;
            });
        }
        status.relays.forEach(function(relay, i) {
            var modeEl = document.getElementById('relayMode' + i);
            var stateEl = document.getElementById('relayStatus' + i);
            if(!modeEl || !stateEl) return;
            modeEl.textContent = T.modes[relay.mode];
            stateEl.textContent = relay.on ? T.on : T.off;
            stateEl.className = 'relay-status ' + (relay.on ? 'on' : 'off');
            for(var m = 0; m < 3; m++) {
                var btn = document.getElementById('modeBtn' + i + '_' + m);
                if(btn) btn.classList.toggle('active', m === relay.mode);
            }
            if(window.pageRules && relay.rules !== window.pageRules[i]) {
                // Refresh the table unless it has unsaved edits; never discard those.
                if(localRulesText(i) === window.pageRules[i]) {
                    showRules(i, relay.rules);
                    window.pageRules[i] = relay.rules;
                } else {
                    document.getElementById('rulesNotice' + i).hidden = false;
                }
            }
        });
    }
    // The table in the device's compact rules text ("1+10:1;1+20:0"), in slot order as
    // Save would store it. Form state values: 0 = ON (active-low LOW), 1 = OFF.
    function localRulesText(relayIdx) {
        var parts = [];
        for(var slot = 0; slot < 10; slot++) {
            var id = 'r' + relayIdx + 'i' + slot;
            if(!document.getElementById(id + '_tr')) continue;
            var p = document.getElementsByName(id + '_p')[0].value;
            var o = parseInt(document.getElementsByName(id + '_o')[0].value, 10) || 0;
            var s = document.getElementsByName(id + '_s')[0].value;
            parts.push(p + (o >= 0 ? '+' : '') + o + ':' + (s == 0 ? 1 : 0));
        }
        return parts.join(';');
    }
    function showRules(relayIdx, text) {
        var table = document.getElementById('ruleTable' + relayIdx);
        while(table.rows.length) table.deleteRow(0);
        if(!text) return;
        text.split(';').forEach(function(part) {
            var m = /^(\d)([+-]\d+):([01])$/.exec(part);
            if(m) addRuleRow(relayIdx, Number(m[1]), Number(m[2]), m[3] === '1' ? 0 : 1);
        });
    }
    // Drops this relay's unsaved edits and shows the rules the device has now.
    function loadServerRules(relayIdx) {
        if(!window.serverRules) return;
        window.pageRules[relayIdx] = window.serverRules[relayIdx];
        showRules(relayIdx, window.serverRules[relayIdx]);
        document.getElementById('rulesNotice' + relayIdx).hidden = true;
    }
    function pollStatus() {
        fetch('/status').then(function(resp) { return resp.json(); }).then(applyStatus).catch(function() {});
    }
    function formatClock(seconds) {
        var h = Math.floor(seconds / 3600) % 24;
        var m = Math.floor(seconds / 60) % 60;
        var s = seconds % 60;
        return String(h).padStart(2, '0') + ':' + String(m).padStart(2, '0') + ':' + String(s).padStart(2, '0');
    }
    function initLiveClock(startSeconds) {
        var el = document.getElementById('liveClock');
        if(!el) return;
        if(window.liveClockTimer) clearInterval(window.liveClockTimer);
        var seconds = startSeconds;
        el.textContent = formatClock(seconds);
        window.liveClockTimer = setInterval(function() {
            seconds++;
            if(seconds >= 86400) { location.reload(); return; }
            el.textContent = formatClock(seconds);
        }, 1000);
    }
    // Egypt standard time (UTC+2, never DST) from the browser's absolute clock. Date.now() is
    // UTC, so the phone's time zone and DST settings don't matter; the getUTC* accessors below
    // read the shifted value without applying the phone's zone. Keep in step with
    // TIME_UTC_OFFSET_SECONDS in app_config.h.
    var STANDARD_UTC_OFFSET_MS = 2 * 3600000;
    function syncClockFromBrowser() {
        var now = new Date(Date.now() + STANDARD_UTC_OFFSET_MS);
        var seconds = now.getUTCHours() * 3600 + now.getUTCMinutes() * 60 + now.getUTCSeconds();
        initLiveClock(seconds);
        fetch('/time-sync?y=' + now.getUTCFullYear() + '&mo=' + (now.getUTCMonth() + 1) + '&d=' + now.getUTCDate() + '&h=' + now.getUTCHours() + '&mi=' + now.getUTCMinutes() + '&s=' + now.getUTCSeconds()).catch(function() {});
    }
    function addRuleRow(relayIdx, prayerIdx, offset, state) {
        var table = document.getElementById('ruleTable' + relayIdx);
        var rowCount = table.getElementsByClassName('rule-row').length;
        if(rowCount >= 10) { alert(T.limit); return; }
        var ruleSlot = 0;
        while(ruleSlot < 10 && document.getElementById('r' + relayIdx + 'i' + ruleSlot + '_tr')) { ruleSlot++; }
        if(ruleSlot >= 10) { alert(T.limit); return; }
        var rowId = 'r' + relayIdx + 'i' + ruleSlot;
        var row = table.insertRow(-1); row.className = 'rule-row'; row.id = rowId + '_tr';
        var pNames = T.prayers;
        var cell1 = row.insertCell(0);
        cell1.innerHTML = '<select name="' + rowId + '_s"><option value="0"' + (state==0?' selected':'') + '>' + T.turnOn + '</option><option value="1"' + (state==1?' selected':'') + '>' + T.turnOff + '</option></select>';
        var cell2 = row.insertCell(1);
        cell2.innerHTML = '<div class="offset-wrap"><input type="number" name="' + rowId + '_o" value="' + offset + '"><span class="unit">' + T.min + '</span></div>';
        var cell3 = row.insertCell(2);
        var s2 = '<select name="' + rowId + '_p">';
        for(var p=0; p<5; p++) { s2 += '<option value="' + p + '"' + (prayerIdx==p?' selected':'') + '>' + pNames[p] + '</option>'; }
        s2 += '</select>'; cell3.innerHTML = s2;
        var cell4 = row.insertCell(3);
        cell4.innerHTML = '<button type="button" class="del-btn" onclick="document.getElementById(\'' + rowId + '_tr\').remove()">X</button>';
    }
    // The board logs in English. Same patterns as translateEventAr() in the ThingsBoard
    // widget (thingsboard/control-panel/control-panel.html); keep the two in step.
    function translateEventAr(text) {
        var STATE = { ON: 'تشغيل', OFF: 'إيقاف' };
        var MODE = { 'AUTO': 'تلقائي', 'MANUAL ON': 'تشغيل يدوي', 'MANUAL OFF': 'إيقاف يدوي' };
        var SOURCE = { web: 'الصفحة المحلية', browser: 'المتصفح' };
        var ENABLED = { enabled: 'مفعّل', disabled: 'متوقف', on: 'مفعّل', off: 'متوقف' };
        function src(s) { return SOURCE[s] || s; }
        var rules = [
            [/^Boot$/, function() { return 'بدء التشغيل'; }],
            [/^RTC ready$/, function() { return 'الساعة (RTC) جاهزة'; }],
            [/^RTC not found; automation waits for NTP or browser time$/, function() { return 'الساعة (RTC) غير موجودة؛ التشغيل التلقائي ينتظر الوقت من NTP أو المتصفح'; }],
            [/^RTC lost power; automation disabled until browser time sync$/, function() { return 'الساعة (RTC) فقدت الطاقة؛ التشغيل التلقائي متوقف حتى مزامنة الوقت من المتصفح'; }],
            [/^RTC time failed sanity check; automation disabled$/, function() { return 'وقت الساعة (RTC) غير صحيح؛ التشغيل التلقائي متوقف'; }],
            [/^AUTO relays held OFF$/, function() { return 'الريلايات التلقائية متوقفة لحين البدء'; }],
            [/^Schedule loaded for today$/, function() { return 'تم تحميل جدول اليوم'; }],
            [/^Schedule missing for today; automation disabled$/, function() { return 'لا يوجد جدول لليوم؛ التشغيل التلقائي متوقف'; }],
            [/^Time synced from (.+); automation (enabled|disabled)$/, function(m) { return 'تمت مزامنة الوقت من ' + src(m[1]) + '؛ التشغيل التلقائي ' + ENABLED[m[2]]; }],
            [/^Schedule CSV uploaded; automation (enabled|disabled)$/, function(m) { return 'تم رفع ملف الجدول؛ التشغيل التلقائي ' + ENABLED[m[1]]; }],
            [/^Automation rules saved \((.+)\)$/, function(m) { return 'تم حفظ القواعد (' + src(m[1]) + ')'; }],
            [/^Relay (\d+) rules saved \((.+)\)$/, function(m) { return 'ريلاي ' + m[1] + ': تم حفظ القواعد (' + src(m[2]) + ')'; }],
            [/^Relay (\d+) mode (AUTO|MANUAL ON|MANUAL OFF); state (ON|OFF) \((.+)\)$/, function(m) { return 'ريلاي ' + m[1] + ': الوضع ' + MODE[m[2]] + '، الحالة ' + STATE[m[3]] + ' (' + src(m[4]) + ')'; }],
            [/^Relay (\d+) (ON|OFF) \((AUTO|MANUAL ON|MANUAL OFF) restore\)$/, function(m) { return 'ريلاي ' + m[1] + ': ' + STATE[m[2]] + ' (استعادة الوضع ' + MODE[m[3]] + ')'; }],
            [/^Relay (\d+) (ON|OFF) \(Auto schedule\)$/, function(m) { return 'ريلاي ' + m[1] + ': ' + STATE[m[2]] + ' (حسب الجدول)'; }],
            [/^ThingsBoard settings saved for (.+)$/, function(m) { return 'تم حفظ إعدادات ThingsBoard لـ ' + m[1]; }],
            [/^ThingsBoard link turned off$/, function() { return 'تم إيقاف الاتصال بـ ThingsBoard'; }],
            [/^Automatic firmware updates (on|off) \((.+)\)$/, function(m) { return 'التحديث التلقائي ' + ENABLED[m[1]] + ' (' + src(m[2]) + ')'; }],
            [/^Firmware install requested \((.+)\)$/, function(m) { return 'تم طلب تثبيت التحديث (' + src(m[1]) + ')'; }],
            [/^WiFi settings saved for (.+)$/, function(m) { return 'تم حفظ إعدادات الواي فاي لشبكة ' + m[1]; }],
            [/^WiFi settings cleared; AP only$/, function() { return 'تم مسح إعدادات الواي فاي؛ نقطة الوصول فقط'; }]
        ];
        for (var i = 0; i < rules.length; i++) {
            var m = rules[i][0].exec(text);
            if (m) return rules[i][1](m);
        }
        return text;
    }
    // Log lines are "<timestamp> - <message>" or "BOOT - <message>".
    function translateLog() {
        var box = document.getElementById('eventLog');
        if (!box || LANG !== 'ar') return;
        box.textContent = box.textContent.split('\n').map(function(line) {
            var i = line.indexOf(' - ');
            if (i < 0) return line;
            var when = line.slice(0, i);
            return (when === 'BOOT' ? 'عند البدء' : when) + ' - ' + translateEventAr(line.slice(i + 3));
        }).join('\n');
    }
    </script>
)raw");
    webServer->sendContent(languageScript());
    webServer->sendContent(String("</head><body><div class='app'><div class='lang'><a href='/lang?l=") + tr("ar", "en") + "&back=" + back + "'>" +
                           tr("عربي", "English") + "</a></div><h1>" + tr("Prayer Automation Hub", "لوحة مواعيد الصلاة") + "</h1><div id='toast' class='toast' role='status'></div>");
}

void sendClockCard(const DateTime &now)
{
    int secondsPastMidnight = (now.hour() * 3600) + (now.minute() * 60) + now.second();
    bool rtcOk = isRtcTimeSane(now);
    bool autoOk = isAutomationActive(now);
    String ok = "status-ok'>";
    String bad = "status-bad'>";

    String clockHtml = "<div class='card top-card'>";
    clockHtml += "<div id='todayDate' class='date'>" + String(tr("Today: ", "اليوم: ")) + formatDate(now) + "</div>";
    clockHtml += "<div id='liveClock' class='clock'>--:--:--</div>";
    clockHtml += "<script>initLiveClock(" + String(secondsPastMidnight) + ");</script>";
    clockHtml += "<p class='note'>" + String(tr("UTC+2 - Standard Winter Time", "توقيت مصر الشتوي (UTC+2) طوال العام")) + "</p>";
    clockHtml += "<div class='status-line'>" + String(tr("RTC", "الساعة (RTC)")) + " <span class='";
    if (usingNtpFallback())
        clockHtml += bad + tr("Not working - using network time", "لا تعمل - يتم استخدام وقت الشبكة");
    else
        clockHtml += rtcOk ? ok + tr("Sane", "سليمة") : bad + tr("Invalid", "غير صحيحة");
    clockHtml += "</span></div>";
    clockHtml += "<div class='status-line'>" + String(tr("Calendar", "الجدول")) + " <span id='calendarStatus' class='" +
                 (schedule.loaded ? ok + tr("Synced", "محمّل") : bad + tr("Missing file", "الملف غير موجود")) + "</span></div>";
    clockHtml += "<div class='status-line'>" + String(tr("Automation", "التشغيل التلقائي")) + " <span id='autoStatus' class='" +
                 (autoOk ? ok + tr("Enabled", "مفعّل") : bad + tr("Disabled", "متوقف")) + "</span></div>";
    NetworkStatus net = getNetworkStatus();
    clockHtml += "<div class='status-line'>" + String(tr("WiFi", "واي فاي")) + " <span class='" +
                 (net.wifiConnected ? ok + net.ip : bad + tr("Not connected", "غير متصل")) + "</span> <a href='/network'>" + tr("Settings", "الإعدادات") + "</a></div>";
    FirmwareStatus fw = getFirmwareStatus();
    clockHtml += "<div class='status-line'>" + String(tr("Firmware", "الإصدار")) + " <span class='status-ok'>" + String(FW_VERSION) + "</span>";
    if (fw.waiting[0] != '\0')
        clockHtml += " <a href='/network'>" + String(tr("Update ", "التحديث ")) + escapeHtml(fw.waiting) + tr(" waiting", " بالانتظار") + "</a>";
    clockHtml += "</div>";
    webServer->sendContent(clockHtml);

    // Always sent (hidden without a schedule) so a CSV upload can fill it in place.
    webServer->sendContent(String("<div id='prayerGrid' class='prayer-grid'") + (schedule.loaded ? "" : " hidden") + ">");
    for (int i = 0; i < PRAYER_COUNT; i++)
    {
        String time = schedule.loaded ? formatMinsToTime(schedule.prayerMins[i]) : String("--:--");
        webServer->sendContent("<div><div class='prayer-name'>" + String(tr(PRAYER_NAMES_EN[i], PRAYER_NAMES_AR[i])) + "</div><div id='prayerTime" + String(i) + "' class='prayer-time'>" + time + "</div></div>");
    }
    webServer->sendContent("</div></div>");
}

void sendUploadForm()
{
    String html = "<div class='card'><h2>" + String(tr("Schedule CSV", "ملف الجدول (CSV)")) + "</h2>";
    html += "<form method='POST' action='/upload' enctype='multipart/form-data' class='upload-row' onsubmit='return uploadSchedule(event,this)'>";
    html += "<input class='file-input' type='file' name='update' accept='.csv'>";
    html += "<input type='submit' class='btn btn-green' value='" + String(tr("Upload New File", "رفع ملف جديد")) + "'>";
    html += "</form></div><form method='POST' action='/' onsubmit='return saveRules(event,this)'>";
    webServer->sendContent(html);
}

void sendRelayCards()
{
    for (int r = 0; r < RELAY_COUNT; r++)
    {
        int relayState = getRelayState(r);
        bool relayOn = relayState == RELAY_ON_STATE;
        RelayMode mode = getRelayMode(r);
        String card = "<div class='card'>";
        card += "<div class='relay-head'><h2>" + String(tr("Relay ", "ريلاي ")) + String(r + 1) + "</h2><div class='relay-badges'>";
        card += "<span id='relayMode" + String(r) + "' class='relay-status'>" + String(modeText(mode)) + "</span>";
        card += "<span id='relayStatus" + String(r) + "' class='relay-status " + (relayOn ? String("on'>") + tr("ON", "يعمل") : String("off'>") + tr("OFF", "متوقف")) + "</span></div></div>";
        card += "<div class='manual-controls'>";
        card += "<button type='button' id='modeBtn" + String(r) + "_0' class='btn btn-light" + String(mode == RELAY_MODE_AUTO ? " active" : "") + "' onclick='setRelayMode(" + String(r) + ",0)'>" + tr("AUTO", "تلقائي") + "</button>";
        card += "<button type='button' id='modeBtn" + String(r) + "_1' class='btn btn-green" + String(mode == RELAY_MODE_MANUAL_ON ? " active" : "") + "' onclick='setRelayMode(" + String(r) + ",1)'>" + tr("ON", "تشغيل") + "</button>";
        card += "<button type='button' id='modeBtn" + String(r) + "_2' class='btn btn-red" + String(mode == RELAY_MODE_MANUAL_OFF ? " active" : "") + "' onclick='setRelayMode(" + String(r) + ",2)'>" + tr("OFF", "إيقاف") + "</button>";
        card += "</div>";
        card += "<div id='rulesNotice" + String(r) + "' class='rules-notice' hidden>" +
                String(tr("Rules were changed from ThingsBoard while you were editing. ", "تم تغيير القواعد من ThingsBoard أثناء التعديل. ")) +
                "<button type='button' class='linkish' onclick='loadServerRules(" + String(r) + ")'>" + tr("Show them", "اعرضها") + "</button>" +
                tr(" (drops your edits); saving here would overwrite them.", " (يلغي تعديلاتك)؛ الحفظ هنا سيستبدلها.") + "</div>";
        card += "<table class='rules-table' id='ruleTable" + String(r) + "'></table>";
        card += "<button type='button' class='btn btn-secondary' onclick='addRuleRow(" + String(r) + ",0,0,0)'>" + tr("Add Rule", "إضافة قاعدة") + "</button>";
        card += "</div>";
        webServer->sendContent(card);
    }

    webServer->sendContent("<div class='card save-card'><input type='submit' id='saveRulesBtn' name='save_rules' class='btn' value='" + String(tr("Save Automation Rules", "حفظ القواعد")) + "'></div></form>");
}

void sendEventLogCard()
{
    String logText = readEventLog();
    if (logText.length() == 0)
        logText = tr("No events yet.", "لا توجد أحداث بعد.");

    webServer->sendContent("<div class='card'><h2>" + String(tr("Event Log", "سجل الأحداث")) + "</h2><div id='eventLog' class='log-box'>" + escapeHtml(logText) + "</div></div>");
}

void sendSavedRulesScript()
{
    char rulesText[RULES_TEXT_MAX];
    String rulesScript = "<script>var pageRules = [";
    for (int r = 0; r < RELAY_COUNT; r++)
    {
        formatRelayRules(r, rulesText, sizeof(rulesText));
        rulesScript += String(r ? "," : "") + "'" + rulesText + "'";
    }
    rulesScript += "];</script>";
    webServer->sendContent(rulesScript);

    webServer->sendContent("<script>window.onload = function() {syncClockFromBrowser();translateLog();pollStatus();setInterval(pollStatus, 3000);");
    for (int r = 0; r < RELAY_COUNT; r++)
    {
        for (int i = 0; i < MAX_RULES; i++)
        {
            if (relayRules[r][i].prayerIndex != -1)
            {
                String initScript = "addRuleRow(" + String(r) + "," + String(relayRules[r][i].prayerIndex) + "," + String(relayRules[r][i].offsetMins) + "," + String(relayRules[r][i].targetState) + ");";
                webServer->sendContent(initScript);
            }
        }
    }
    webServer->sendContent("};</script></div></body></html>");
    webServer->sendContent("");
}

void handleRoot()
{
    if (webServer->hasArg("save_rules"))
    {
        saveRulesFromRequest();
        if (isAjax())
        {
            sendStatusJson();
            return;
        }
        webServer->sendHeader("Location", "/");
        webServer->send(303, "text/html", "<html><body>Redirecting...</body></html>");
        return;
    }

    DateTime now = currentTime(*clockRtc);
    detectLanguage();

    webServer->sendHeader("Cache-Control", "no-cache");
    webServer->setContentLength(CONTENT_LENGTH_UNKNOWN);
    webServer->send(200, "text/html", "");

    sendPageHeader();
    sendClockCard(now);
    sendUploadForm();
    sendRelayCards();
    sendEventLogCard();
    sendSavedRulesScript();
}

void handleRelayControl()
{
    if (!webServer->hasArg("relay"))
    {
        webServer->send(400, "text/plain", "Missing relay");
        return;
    }

    int relayIndex = webServer->arg("relay").toInt();
    if (relayIndex < 0 || relayIndex >= RELAY_COUNT)
    {
        webServer->send(400, "text/plain", "Invalid relay");
        return;
    }

    RelayMode mode = RELAY_MODE_AUTO;
    if (webServer->hasArg("mode"))
    {
        int rawMode = webServer->arg("mode").toInt();
        if (rawMode == RELAY_MODE_MANUAL_ON)
            mode = RELAY_MODE_MANUAL_ON;
        else if (rawMode == RELAY_MODE_MANUAL_OFF)
            mode = RELAY_MODE_MANUAL_OFF;
    }
    else if (webServer->hasArg("state"))
    {
        mode = webServer->arg("state").toInt() == RELAY_ON_STATE ? RELAY_MODE_MANUAL_ON : RELAY_MODE_MANUAL_OFF;
    }
    else
    {
        webServer->send(400, "text/plain", "Missing mode");
        return;
    }

    DateTime now = currentTime(*clockRtc);
    int currentMinsPastMidnight = (now.hour() * 60) + now.minute();
    bool canUseAutomation = isAutomationEnabled() && schedule.loaded && isRtcTimeSane(now);
    changeRelayMode(relayIndex, mode, currentMinsPastMidnight, schedule.prayerMins, now, canUseAutomation, "web");
    sendStatusJson();
}

void handleLog()
{
    webServer->sendHeader("Cache-Control", "no-cache");
    webServer->send(200, "text/plain; charset=utf-8", readEventLog());
}

void handleTimeSync()
{
    if (!webServer->hasArg("y") || !webServer->hasArg("mo") || !webServer->hasArg("d") || !webServer->hasArg("h") || !webServer->hasArg("mi") || !webServer->hasArg("s"))
    {
        webServer->send(400, "text/plain", "Missing time fields");
        return;
    }

    int year = webServer->arg("y").toInt();
    int month = webServer->arg("mo").toInt();
    int day = webServer->arg("d").toInt();
    int hour = webServer->arg("h").toInt();
    int minute = webServer->arg("mi").toInt();
    int second = webServer->arg("s").toInt();

    if (year < RTC_MIN_VALID_YEAR || year > RTC_MAX_VALID_YEAR || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59)
    {
        webServer->send(400, "text/plain", "Invalid time fields");
        return;
    }

    DateTime synced(year, month, day, hour, minute, second);
    applyClockSync(*clockRtc, *automationEnabled, synced, "browser");
    webServer->send(200, "text/plain", "OK");
}

void handleFileUpload()
{
    HTTPUpload &upload = webServer->upload();

    if (upload.status == UPLOAD_FILE_START)
    {
        uploadSaved = false;
        uploadFile = LittleFS.open("/schedule.csv", "w");
    }
    else if (upload.status == UPLOAD_FILE_WRITE)
    {
        if (uploadFile && upload.currentSize > 0)
            uploadFile.write(upload.buf, upload.currentSize);
    }
    else if (upload.status == UPLOAD_FILE_END)
    {
        if (uploadFile)
        {
            uploadFile.close();
            uploadSaved = true;
            DateTime now = currentTime(*clockRtc);
            bool loaded = loadTodaySchedule(now.month(), now.day());
            if (automationEnabled != nullptr)
                *automationEnabled = isRtcTimeSane(now) && loaded;
            appendEventLog(now, String("Schedule CSV uploaded; automation ") + (isAutomationEnabled() ? "enabled" : "disabled"));
            restoreAllRelaysFromCurrentModes(now);
        }
    }
}

void handleUploadSuccess()
{
    if (isAjax())
    {
        detectLanguage();
        if (uploadSaved)
            sendStatusJson();
        else
            webServer->send(500, "text/plain; charset=utf-8", tr("The file could not be saved.", "تعذّر حفظ الملف."));
        return;
    }
    webServer->sendHeader("Location", "/");
    webServer->send(303, "text/html", "<html><body>Redirecting...</body></html>");
}

// Polled by the main page every 3 s.
void handleStatus()
{
    sendStatusJson();
}

void redirectTo(const char *location)
{
    webServer->sendHeader("Location", location);
    webServer->send(303, "text/html", "<html><body>Redirecting...</body></html>");
}

// Result notices on the settings page, by the query key the redirect adds.
const char *networkNotice(const String &key)
{
    if (key == "error")
        return tr("Static IP, gateway and subnet (and DNS, if set) must be valid IPv4 addresses.", "عنوان IP الثابت والبوابة وقناع الشبكة (و DNS إن وُجد) يجب أن تكون عناوين IPv4 صحيحة.");
    if (key == "saved")
        return tr("Saved. Joining the network...", "تم الحفظ. جارٍ الاتصال بالشبكة...");
    if (key == "tb_saved")
        return tr("ThingsBoard settings saved.", "تم حفظ إعدادات ThingsBoard.");
    if (key == "fw_check")
        return tr("Asked ThingsBoard for an assigned update. This page shows it in a few seconds if one is waiting.", "تم سؤال ThingsBoard عن تحديث. ستظهر هنا خلال ثوانٍ إن كان هناك تحديث.");
    if (key == "fw_install")
        return tr("Install requested. It starts once all relays are OFF and no rule is due in 15 minutes.", "تم طلب التثبيت. يبدأ عندما تتوقف كل الريلايات ولا توجد قاعدة خلال 15 دقيقة.");
    if (key == "fw_saved")
        return tr("Firmware setting saved.", "تم حفظ إعداد التحديث.");
    return "";
}

// Ends a settings-page POST: a message for the page's JavaScript, or a redirect back to
// the page with `key` in the query string when the browser submitted the form itself.
void finishNetworkAction(const char *key, bool ok = true)
{
    if (isAjax())
    {
        detectLanguage();
        webServer->send(ok ? 200 : 400, "text/plain; charset=utf-8", networkNotice(key));
        return;
    }
    redirectTo((String("/network?n=") + key).c_str());
}

String textField(const char *label, const char *name, const String &value, const char *type = "text", const char *placeholder = "")
{
    return "<label class='field'>" + String(label) + "<input type='" + type + "' name='" + name + "' value='" + escapeHtml(value) + "' placeholder='" + placeholder + "'></label>";
}

String thingsBoardStatusHtml()
{
    if (isThingsBoardConnected())
        return String("status-ok'>") + tr("Connected", "متصل");
    return String("status-bad'>") + (isThingsBoardStarted() ? tr("Not connected", "غير متصل") : tr("Not configured", "غير مُعَد"));
}

void sendThingsBoardForm()
{
    ThingsBoardSettings saved = loadThingsBoardSettings();
    String form = "<form method='POST' action='/thingsboard' class='card upload-row' onsubmit='return postForm(event,this)'><h2>ThingsBoard</h2>";
    form += "<p class='note'>" + String(tr("Copy the access token from the device page in ThingsBoard. Leave it empty to turn the link off.",
                                           "انسخ رمز الوصول (access token) من صفحة الجهاز في ThingsBoard. اتركه فارغًا لإيقاف الاتصال."));
    if (isThingsBoardStarted())
        form += tr(" Saving restarts the board; relays go OFF for about 10 seconds.", " الحفظ يعيد تشغيل اللوحة، وتتوقف الريلايات حوالي 10 ثوانٍ.");
    form += "</p>";
    form += textField(tr("Device access token", "رمز وصول الجهاز"), "token", "", "password", saved.token.length() ? tr("(unchanged)", "(بدون تغيير)") : "");
    form += textField(tr("MQTT host", "خادم MQTT"), "host", saved.host);
    form += textField(tr("MQTT port", "منفذ MQTT"), "port", String(saved.port), "number");
    form += "<label class='field'><span><input type='checkbox' name='tls' value='1'" + String(saved.useTls ? " checked" : "") + "> " + tr("TLS (port 8883)", "TLS (المنفذ 8883)") + "</span></label>";
    form += textField(tr("Firmware update host (plain HTTP)", "خادم تحديث البرنامج (HTTP عادي)"), "http_host", saved.httpHost);
    form += textField(tr("Firmware update port", "منفذ تحديث البرنامج"), "http_port", String(saved.httpPort), "number");
    form += "<label class='field'><span><input type='checkbox' name='clear_token' value='1'> " + String(tr("Remove saved token", "حذف الرمز المحفوظ")) + "</span></label>";
    form += "<input type='submit' class='btn' value='" + String(tr("Save ThingsBoard Settings", "حفظ إعدادات ThingsBoard")) + "'></form>";
    webServer->sendContent(form);
}

void handleThingsBoardSave()
{
    ThingsBoardSettings settings = loadThingsBoardSettings();
    String token = webServer->arg("token");
    token.trim();
    if (webServer->hasArg("clear_token"))
        settings.token = "";
    else if (token.length() > 0)
        settings.token = token;

    String host = webServer->arg("host");
    String httpHost = webServer->arg("http_host");
    host.trim();
    httpHost.trim();
    long port = webServer->arg("port").toInt();
    long httpPort = webServer->arg("http_port").toInt();
    if (host.length() > 0)
        settings.host = host;
    if (httpHost.length() > 0)
        settings.httpHost = httpHost;
    if (port > 0 && port <= 65535)
        settings.port = port;
    if (httpPort > 0 && httpPort <= 65535)
        settings.httpPort = httpPort;
    settings.useTls = webServer->hasArg("tls");

    saveThingsBoardSettings(settings);
    appendEventLog(currentTime(*clockRtc), settings.token.length() ? "ThingsBoard settings saved for " + settings.host : String("ThingsBoard link turned off"));
    requestThingsBoardReconfigure();
    finishNetworkAction("tb_saved");
}

void sendFirmwareCard()
{
    FirmwareStatus fw = getFirmwareStatus();
    String card = "<div id='fwCard' data-refresh class='card upload-row'><h2>" + String(tr("Firmware", "البرنامج الثابت")) + "</h2>";
    card += "<div class='status-line'>" + String(tr("Running", "الإصدار الحالي")) + " <span class='status-ok'>" + String(FW_TITLE) + " " + FW_VERSION + "</span></div>";
    if (fw.waiting[0] != '\0')
    {
        String when = fw.installRequested || fw.autoUpdate ? tr("installs once all relays are OFF and no rule is due in 15 min", "يُثبَّت عندما تتوقف كل الريلايات ولا توجد قاعدة خلال 15 دقيقة")
                                                           : tr("waiting for Install", "بانتظار التثبيت");
        card += "<div class='status-line'>" + String(tr("Update", "التحديث")) + " <span class='status-bad'>" + escapeHtml(fw.waiting) + " - " + when + "</span></div>";
    }
    if (fw.lastError[0] != '\0')
        card += "<div class='status-line'>" + String(tr("Last attempt", "آخر محاولة")) + " <span class='status-bad'>" + escapeHtml(fw.lastError) + "</span></div>";
    card += "<p class='note'>" + String(tr("Updates are assigned in ThingsBoard. The board finds them on its own (pushed live, or within 30 minutes) and restarts itself to install; relays go OFF for about 10 seconds.",
                                           "التحديثات تُعيَّن من ThingsBoard. تجدها اللوحة بنفسها (فورًا أو خلال 30 دقيقة) وتعيد التشغيل لتثبيتها، وتتوقف الريلايات حوالي 10 ثوانٍ.")) + "</p>";

    card += "<form method='POST' action='/firmware' class='upload-row' onsubmit='return postForm(event,this)'>";
    card += "<label class='field'><span><input type='checkbox' name='auto_update' value='1'" + String(fw.autoUpdate ? " checked" : "") + "> " + tr("Install updates automatically", "تثبيت التحديثات تلقائيًا") + "</span></label>";
    card += "<button type='submit' name='action' value='save' class='btn btn-secondary'>" + String(tr("Save", "حفظ")) + "</button>";
    card += "<button type='submit' name='action' value='check' class='btn btn-light'>" + String(tr("Check for update now", "البحث عن تحديث الآن")) + "</button>";
    if (fw.waiting[0] != '\0' && !fw.autoUpdate && !fw.installRequested)
        card += "<button type='submit' name='action' value='install' class='btn btn-green'>" + String(tr("Install ", "تثبيت ")) + escapeHtml(fw.waiting) + "</button>";
    card += "</form></div>";
    webServer->sendContent(card);
}

void handleFirmwareAction()
{
    String action = webServer->arg("action");
    DateTime now = currentTime(*clockRtc);
    if (action == "save")
    {
        bool enabled = webServer->hasArg("auto_update");
        setAutoUpdate(enabled);
        appendEventLog(now, String("Automatic firmware updates ") + (enabled ? "on" : "off") + " (web)");
        finishNetworkAction("fw_saved");
    }
    else if (action == "install" && requestFirmwareInstall())
    {
        appendEventLog(now, "Firmware install requested (web)");
        finishNetworkAction("fw_install");
    }
    else
    {
        requestFirmwareCheck();
        finishNetworkAction("fw_check");
    }
}

void sendNetworkStatusCard(const NetworkSettings &saved)
{
    NetworkStatus net = getNetworkStatus();
    String card = "<div id='netStatus' data-refresh class='card'><h2>" + String(tr("Network Status", "حالة الشبكة")) + "</h2>";
    String wifiLabel = String("<div class='status-line'>") + tr("WiFi", "واي فاي");
    if (net.wifiConnected)
        card += wifiLabel + " <span class='status-ok'>" + escapeHtml(net.ssid) + " - " + net.ip + " (" + String(net.rssi) + " dBm)</span></div>";
    else
        card += wifiLabel + " <span class='status-bad'>" + String(saved.ssid.length() ? tr("Not connected", "غير متصل") : tr("Not configured", "غير مُعَد")) + "</span></div>";
    card += "<div class='status-line'>" + String(tr("Setup AP", "نقطة الإعداد")) + " <span class='status-ok'>" + String(AP_SSID) + " - " + net.apIp + " (" + String(net.apClients) + tr(" connected", " متصل") + ")</span></div>";
    card += "<div class='status-line'>NTP <span class='" + (hasNtpSynced() ? String("status-ok'>") + tr("Synced", "متزامن") : String("status-bad'>") + tr("Waiting", "بالانتظار")) + "</span></div>";
    card += "<div class='status-line'>ThingsBoard <span class='" + thingsBoardStatusHtml() + "</span></div>";
    if (net.wifiConnected)
        card += "<p class='note'>" + String(tr("On your network: ", "على شبكتك: ")) + "http://" + net.ip + tr(" or ", " أو ") + "http://" + String(NETWORK_HOSTNAME) + ".local</p>";
    card += "</div>";
    webServer->sendContent(card);
}

void handleNetworkPage()
{
    NetworkSettings saved = loadNetworkSettings();
    detectLanguage();

    webServer->sendHeader("Cache-Control", "no-cache");
    webServer->setContentLength(CONTENT_LENGTH_UNKNOWN);
    webServer->send(200, "text/html", "");

    sendPageHeader("/network");
    sendNetworkStatusCard(saved);

    // Only after a form was submitted without JavaScript; otherwise notices are toasts.
    String noticeKey = webServer->arg("n");
    const char *notice = networkNotice(noticeKey);
    if (notice[0] != '\0')
        webServer->sendContent(String("<div class='card ") + (noticeKey == "error" ? "status-bad" : "status-ok") + "'>" + notice + "</div>");

    sendFirmwareCard();

    String form = "<form method='POST' action='/network' class='card upload-row' onsubmit='return postForm(event,this)'><h2>" + String(tr("WiFi Network", "شبكة الواي فاي")) + "</h2>";
    form += "<p class='note'>" + String(tr("The setup AP stays on either way. Leave the network name empty to run AP only.", "نقطة الإعداد تبقى تعمل في كل الأحوال. اترك اسم الشبكة فارغًا للعمل بنقطة الإعداد فقط.")) + "</p>";
    form += textField(tr("Network name (SSID)", "اسم الشبكة (SSID)"), "ssid", saved.ssid);
    form += textField(tr("Password", "كلمة المرور"), "password", "", "password", saved.password.length() ? tr("(unchanged)", "(بدون تغيير)") : "");
    form += "<label class='field'><span><input type='checkbox' name='static' value='1'" + String(saved.useStaticIp ? " checked" : "") + "> " + tr("Static IP", "عنوان IP ثابت") + "</span></label>";
    form += textField(tr("IP address", "عنوان IP"), "ip", saved.ip, "text", "192.168.1.50");
    form += textField(tr("Gateway", "البوابة (Gateway)"), "gateway", saved.gateway, "text", "192.168.1.1");
    form += textField(tr("Subnet mask", "قناع الشبكة"), "subnet", saved.subnet, "text", "255.255.255.0");
    form += textField(tr("DNS (optional)", "DNS (اختياري)"), "dns", saved.dns, "text", tr("same as gateway", "مثل البوابة"));
    form += "<input type='submit' class='btn' value='" + String(tr("Save and Connect", "حفظ واتصال")) + "'>";
    form += "<a class='btn btn-light' href='/' style='text-align:center;text-decoration:none;line-height:24px'>" + String(tr("Back", "رجوع")) + "</a></form>";
    webServer->sendContent(form);
    sendThingsBoardForm();

    webServer->sendContent("</div></body></html>");
    webServer->sendContent("");
}

// Saves the visitor's language choice for a year and returns to the page they were on.
void handleLanguage()
{
    String chosen = webServer->arg("l") == "en" ? "en" : "ar";
    const char *back = webServer->arg("back") == "/network" ? "/network" : "/";
    webServer->sendHeader("Set-Cookie", "lang=" + chosen + "; Path=/; Max-Age=31536000");
    redirectTo(back);
}

void handleNetworkSave()
{
    NetworkSettings saved = loadNetworkSettings();
    NetworkSettings settings;
    settings.ssid = webServer->arg("ssid");
    settings.password = webServer->arg("password");
    settings.useStaticIp = webServer->hasArg("static");
    settings.ip = webServer->arg("ip");
    settings.gateway = webServer->arg("gateway");
    settings.subnet = webServer->arg("subnet");
    settings.dns = webServer->arg("dns");
    settings.ssid.trim();
    settings.ip.trim();
    settings.gateway.trim();
    settings.subnet.trim();
    settings.dns.trim();

    // A blank password keeps the saved one, unless the network itself changed.
    if (settings.password.length() == 0 && settings.ssid == saved.ssid)
        settings.password = saved.password;

    IPAddress check;
    bool staticIpValid = check.fromString(settings.ip) && check.fromString(settings.gateway) && check.fromString(settings.subnet) && (settings.dns.length() == 0 || check.fromString(settings.dns));
    if (settings.useStaticIp && !staticIpValid)
    {
        finishNetworkAction("error", false);
        return;
    }

    saveNetworkSettings(settings);
    appendEventLog(currentTime(*clockRtc), settings.ssid.length() ? "WiFi settings saved for " + settings.ssid : String("WiFi settings cleared; AP only"));
    requestNetworkReconnect();
    finishNetworkAction("saved");
}
}

void configureWebServer(WebServer &server, RTC_DS3231 &rtc, bool *automationEnabledFlag)
{
    webServer = &server;
    clockRtc = &rtc;
    automationEnabled = automationEnabledFlag;

    server.on("/", HTTP_GET, handleRoot);
    server.on("/", HTTP_POST, handleRoot);
    server.on("/relay", HTTP_GET, handleRelayControl);
    server.on("/status", HTTP_GET, handleStatus);
    server.on("/log", HTTP_GET, handleLog);
    server.on("/time-sync", HTTP_GET, handleTimeSync);
    server.on("/upload", HTTP_POST, handleUploadSuccess, handleFileUpload);
    server.on("/network", HTTP_GET, handleNetworkPage);
    server.on("/network", HTTP_POST, handleNetworkSave);
    server.on("/thingsboard", HTTP_POST, handleThingsBoardSave);
    server.on("/firmware", HTTP_POST, handleFirmwareAction);
    server.on("/lang", HTTP_GET, handleLanguage);

    // detectLanguage() reads the "lang" cookie; WebServer only keeps headers it is told to.
    static const char *collectedHeaders[] = {"Cookie"};
    server.collectHeaders(collectedHeaders, 1);
}

