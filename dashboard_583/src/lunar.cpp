#include "lunar.h"
#include "lunar_data.h"
#include <string.h>

// ── 日数换算（Howard Hinnant 算法）──────────────────────
static long daysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + (long)doe - 719468L;
}

static void civilFromDays(long z, int &y, int &m, int &d) {
    z += 719468;
    const long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (int)yoe + (int)era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = (int)(doy - (153 * mp + 2) / 5 + 1);
    m = (int)(mp < 10 ? mp + 3 : mp - 9);
    y += (m <= 2);
}

static long dayBase2023() {
    static long base = 0;
    if (base == 0) base = daysFromCivil(2023, 1, 1);
    return base;
}

// ── 公历 ↔ 农历 ─────────────────────────────────────────
bool solarToLunar(int y, int m, int d, LunarDate &out) {
    long off = daysFromCivil(y, m, d) - dayBase2023();
    int idx = -1;
    for (int i = 0; i < LUNAR_YEAR_COUNT; i++) {
        if (LUNAR_YEARS[i].cny <= off) idx = i;
        else break;
    }
    if (idx < 0) return false;

    const LunarYearInfo &yi = LUNAR_YEARS[idx];
    long rem = off - yi.cny;
    int k = 0;
    for (int mm = 1; mm <= 12; mm++) {
        int len = ((yi.mask >> k) & 1) ? 30 : 29;
        if (rem < len) {
            out.year = LUNAR_YEAR_BASE + idx; out.month = mm; out.day = (int)rem + 1; out.leap = false;
            return true;
        }
        rem -= len; k++;

        if (yi.leap == mm) {
            len = ((yi.mask >> k) & 1) ? 30 : 29;
            if (rem < len) {
                out.year = LUNAR_YEAR_BASE + idx; out.month = mm; out.day = (int)rem + 1; out.leap = true;
                return true;
            }
            rem -= len; k++;
        }
    }
    return false;
}

bool lunarToSolar(int ly, int lm, int ld, bool leap, int &sy, int &sm, int &sd) {
    int idx = ly - LUNAR_YEAR_BASE;
    if (idx < 0 || idx >= LUNAR_YEAR_COUNT) return false;
    if (lm < 1 || lm > 12 || ld < 1 || ld > 30) return false;

    const LunarYearInfo &yi = LUNAR_YEARS[idx];
    long off = yi.cny;
    int k = 0;
    for (int mm = 1; mm <= 12; mm++) {
        int len = ((yi.mask >> k) & 1) ? 30 : 29;
        if (mm == lm && !leap) {
            if (ld > len) return false;
            off += ld - 1;
            civilFromDays(dayBase2023() + off, sy, sm, sd);
            return true;
        }
        off += len; k++;
        if (yi.leap == mm) {
            int llen = ((yi.mask >> k) & 1) ? 30 : 29;
            if (mm == lm && leap) {
                if (ld > llen) return false;
                off += ld - 1;
                civilFromDays(dayBase2023() + off, sy, sm, sd);
                return true;
            }
            off += llen; k++;
        }
    }
    return false;
}

// ── 干支 ────────────────────────────────────────────────
static const char *GAN[10] = {"甲", "乙", "丙", "丁", "戊", "己", "庚", "辛", "壬", "癸"};
static const char *ZHI[12] = {"子", "丑", "寅", "卯", "辰", "巳", "午", "未", "申", "酉", "戌", "亥"};

static void gzName(int idx, char *out) {
    idx = ((idx % 60) + 60) % 60;
    strcpy(out, GAN[idx % 10]);
    strcat(out, ZHI[idx % 12]);
}

int dayGanzhiIndex(int y, int m, int d) {
    // JDN（Gregorian 公历）
    int a = (14 - m) / 12;
    int yy = y + 4800 - a;
    int mm = m + 12 * a - 3;
    long jdn = d + (153L * mm + 2) / 5 + 365L * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
    // 实测锚点：2024-02-10 为甲辰日（索引 40）→ idx = (JDN + 49) % 60
    return (int)((jdn + 49) % 60);
}

void ganzhiYear(int lunarYear, char *out) {
    gzName((lunarYear - 4) % 60, out);
}

void ganzhiMonth(int lunarYear, int lunarMonth, char *out) {
    int yearStem = (lunarYear - 4) % 10;
    if (yearStem < 0) yearStem += 10;
    int m = lunarMonth;
    if (m < 1) m = 1;
    if (m > 12) m = 12;
    int stem = ((yearStem % 5) * 2 + 2 + (m - 1)) % 10;   // 甲己年丙作首
    int branch = (m + 1) % 12;                             // 正月建寅
    strcpy(out, GAN[stem]);
    strcat(out, ZHI[branch]);
}

void ganzhiDay(int y, int m, int d, char *out) { gzName(dayGanzhiIndex(y, m, d), out); }

int jianchuIndex(int y, int m, int d, const LunarDate &ld) {
    int dayBranch = dayGanzhiIndex(y, m, d) % 12;
    int monthBranch = (ld.month + 1) % 12;   // 正月=寅(2) … 冬月=子(0) 腊月=丑(1)
    return (dayBranch - monthBranch + 12) % 12;
}

// ── 中文名 ──────────────────────────────────────────────
static const char *MONTH_NAMES[13] = {
    "", "正月", "二月", "三月", "四月", "五月", "六月",
    "七月", "八月", "九月", "十月", "冬月", "腊月"
};
static const char *LEAP_MONTH_NAMES[13] = {
    "", "闰正月", "闰二月", "闰三月", "闰四月", "闰五月", "闰六月",
    "闰七月", "闰八月", "闰九月", "闰十月", "闰冬月", "闰腊月"
};
static const char *DAY_NAMES[31] = {
    "", "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十"
};

const char *lunarMonthName(int month, bool leap) {
    if (month < 1 || month > 12) return "";
    return leap ? LEAP_MONTH_NAMES[month] : MONTH_NAMES[month];
}

const char *lunarDayName(int day) {
    if (day < 1 || day > 30) return "";
    return DAY_NAMES[day];
}
