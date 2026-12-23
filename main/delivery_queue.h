#pragma once
/*
 * Warteschlange für Alarm-Zustellungen (E-Mail, Wordclock, weitere Adressen).
 * Reine Logik ohne ESP-Aufrufe (am PC testbar). Jeder Auftrag bleibt stehen, bis er zugestellt,
 * überholt (Entwarnung) oder älter als 24 h ist. Der Aufrufer sorgt für die Sperre (Mutex).
 */
#include <stdint.h>
#include <string.h>

enum job_kind_t : uint8_t { JOB_WC_ON, JOB_WC_OFF, JOB_HOOK_ON, JOB_HOOK_OFF, JOB_MAIL };

struct mail_t {
    char subject[128];
    char body[760];
};

struct job_t {
    bool used;
    bool test;          // Testknopf: nur ein Versuch
    job_kind_t kind;
    uint8_t rule;
    uint16_t tries;
    uint32_t seq;
    uint32_t done_mask; // bereits erfolgreich aufgerufene Adressen (JOB_HOOK_*)
    uint64_t id;
    int64_t created_s, next_s;
    char name[24], what[24], value[24];
    mail_t mail;
};

constexpr int64_t kJobMaxAge = 24 * 3600;

struct delivery_queue_t {
    job_t *jobs;
    int cap;
    uint32_t next_seq;

    static int rank(job_kind_t k) { return k == JOB_MAIL ? 2 : k == JOB_HOOK_ON || k == JOB_HOOK_OFF ? 1 : 0; }

    /* 10 s, 20 s, 40 s … höchstens alle 10 min; Mails höchstens stündlich (sonst sperren
       Mail-Anbieter bei falschem Passwort das Konto) */
    static int64_t backoff(job_kind_t kind, int tries)
    {
        const int64_t max = kind == JOB_MAIL ? 3600 : 600;
        int64_t d = kind == JOB_MAIL ? 30 : 10;
        for (int i = 1; i < tries && d < max; i++) d *= 2;
        return d < max ? d : max;
    }

    job_t *add(job_kind_t kind, uint64_t id, uint8_t rule, int64_t now)
    {
        job_t *slot = nullptr, *oldest = nullptr;
        for (int i = 0; i < cap; i++) {
            if (!jobs[i].used) {
                slot = &jobs[i];
                break;
            }
            // voll: zuerst die älteste Mail opfern, nie einen neueren Alarm verlieren
            if (!oldest || rank(jobs[i].kind) > rank(oldest->kind) ||
                (rank(jobs[i].kind) == rank(oldest->kind) && jobs[i].seq < oldest->seq)) {
                oldest = &jobs[i];
            }
        }
        if (!slot) slot = oldest;
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        slot->kind = kind;
        slot->id = id;
        slot->rule = rule;
        slot->seq = ++next_seq;
        slot->created_s = slot->next_s = now;
        return slot;
    }

    /* Überholte Aufträge entfernen (id = 0: alle Sensoren). */
    void cancel(job_kind_t kind, uint64_t id, uint8_t rule)
    {
        for (int i = 0; i < cap; i++) {
            job_t &j = jobs[i];
            if (j.used && !j.test && j.kind == kind && (id == 0 || (j.id == id && j.rule == rule))) j.used = false;
        }
    }

    void cancel_kind(job_kind_t kind) { cancel(kind, 0, 0); }

    /* Nächster fälliger Auftrag: Wordclock vor Adressen vor E-Mail, sonst der Reihe nach. */
    job_t *due(int64_t now)
    {
        job_t *best = nullptr;
        for (int i = 0; i < cap; i++) {
            job_t &j = jobs[i];
            if (!j.used || j.next_s > now) continue;
            if (!best || rank(j.kind) < rank(best->kind) || (rank(j.kind) == rank(best->kind) && j.seq < best->seq)) {
                best = &j;
            }
        }
        return best;
    }

    /* Sekunden bis zum nächsten Auftrag, -1 = keiner */
    int64_t wait_s(int64_t now) const
    {
        int64_t w = -1;
        for (int i = 0; i < cap; i++) {
            if (!jobs[i].used) continue;
            const int64_t d = jobs[i].next_s > now ? jobs[i].next_s - now : 0;
            if (w < 0 || d < w) w = d;
        }
        return w;
    }

    /* Ergebnis eines Versuchs. Rückgabe: true = Auftrag endgültig aufgegeben. */
    bool finish(uint32_t seq, bool ok, uint32_t done_mask, int64_t now)
    {
        for (int i = 0; i < cap; i++) {
            job_t &j = jobs[i];
            if (!j.used || j.seq != seq) continue;
            j.done_mask |= done_mask;
            j.tries++;
            if (ok || j.test) {
                j.used = false;
                return false;
            }
            if (now - j.created_s > kJobMaxAge) {
                j.used = false;
                return true;
            }
            j.next_s = now + backoff(j.kind, j.tries);
            return false;
        }
        return false; // inzwischen überholt
    }

    bool pending(uint64_t id, uint8_t rule, bool mail) const
    {
        for (int i = 0; i < cap; i++) {
            const job_t &j = jobs[i];
            if (j.used && !j.test && j.id == id && j.rule == rule && (j.kind == JOB_MAIL) == mail) return true;
        }
        return false;
    }

    int count() const
    {
        int n = 0;
        for (int i = 0; i < cap; i++) n += jobs[i].used ? 1 : 0;
        return n;
    }
};
