#ifndef DASH_LUNAR_H
#define DASH_LUNAR_H

#include <stdint.h>

struct LunarDate {
    int year;      // 农历年
    int month;     // 1..12
    int day;       // 1..30
    bool leap;     // 是否闰月
};

// 公历 → 农历（表范围 2023..2050）
bool solarToLunar(int y, int m, int d, LunarDate &out);

// 农历 → 公历
bool lunarToSolar(int ly, int lm, int ld, bool leap, int &sy, int &sm, int &sd);

// 日干支序号 0..59（0=甲子）
int dayGanzhiIndex(int y, int m, int d);

// 年/月/日干支字符串，如 "丙午" "庚子" "丁卯"（UTF-8，4 字节 + 结束符）
void ganzhiYear(int lunarYear, char *out);
void ganzhiMonth(int lunarYear, int lunarMonth, char *out);
void ganzhiDay(int y, int m, int d, char *out);

// 建除十二神序号 0..11（0=建，1=除 …）
int jianchuIndex(int y, int m, int d, const LunarDate &ld);

// 农历月/日的中文名，如 "冬月" "十一"
const char *lunarMonthName(int month, bool leap);
const char *lunarDayName(int day);

// 下一个节气（表覆盖 2000..2099）：daysLeft==0 表示今天就是该节气
bool nextSolarTerm(int Y, int M, int D, char *name, int &termY, int &termM,
                   int &termD, int &daysLeft);

#endif
