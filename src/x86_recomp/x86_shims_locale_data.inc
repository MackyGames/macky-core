// Locale rows for the 22 game languages (sims2-mac/AGENTS.md) plus what the CRT needs from them.
// Values follow Windows Vista/7 NLS (the era of the game's exe), from memory of the real tables:
// they are NOT checked by a native speaker yet. Included by x86_shims_locale.cpp only.
//
// names: "Monday|...|Sunday" (Windows order, SDAYNAME1 = Monday), same for abbreviations; months January..December.

struct Row {
    uint32_t lcid;
    const char *iso639, *iso3166, *abbr_lang, *abbr_ctry;
    const char *eng_lang, *eng_ctry, *native_lang, *native_ctry;
    uint16_t country, acp, oemcp, maccp;
    const char* icu; // ICU collation locale
    const char *dec, *thou, *group, *list;
    uint8_t measure, paper; // IMEASURE (0 metric), IPAPERSIZE (DMPAPER_*: 1 letter, 9 A4)
    const char *curr, *intl;
    uint8_t cdigits, icurr, ineg;
    const char *sdate, *ldate, *tfmt, *ymfmt, *dsep, *tsep;
    uint8_t itime;
    const char *am, *pm;
    uint8_t firstday, firstweek, calendar;
    const char *days, *adays, *months, *amonths;
};

#define NAMES_EN_DAYS "Monday|Tuesday|Wednesday|Thursday|Friday|Saturday|Sunday"
#define NAMES_EN_ADAYS "Mon|Tue|Wed|Thu|Fri|Sat|Sun"
#define NAMES_EN_MONTHS "January|February|March|April|May|June|July|August|September|October|November|December"
#define NAMES_EN_AMONTHS "Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec"
#define NAMES_PT_DAYS "segunda-feira|terça-feira|quarta-feira|quinta-feira|sexta-feira|sábado|domingo"
#define NAMES_PT_ADAYS "seg|ter|qua|qui|sex|sáb|dom"
#define NAMES_PT_MONTHS "janeiro|fevereiro|março|abril|maio|junho|julho|agosto|setembro|outubro|novembro|dezembro"
#define NAMES_PT_AMONTHS "jan|fev|mar|abr|mai|jun|jul|ago|set|out|nov|dez"
#define NAMES_NUM_MONTHS "1月|2月|3月|4月|5月|6月|7月|8月|9月|10月|11月|12月"
#define NAMES_KO_MONTHS "1월|2월|3월|4월|5월|6월|7월|8월|9월|10월|11월|12월"
#define NAMES_NB_DAYS "mandag|tirsdag|onsdag|torsdag|fredag|lørdag|søndag"
#define NAMES_CJK_MONTHS "一月|二月|三月|四月|五月|六月|七月|八月|九月|十月|十一月|十二月"
#define NAMES_ZH_DAYS "星期一|星期二|星期三|星期四|星期五|星期六|星期日"

// clang-format off
const Row kRows[] = {
    {0x0404, "zh", "TW", "CHT", "TWN", "Chinese (Traditional)", "Taiwan", "中文(繁體)", "台灣",
     886, 950, 950, 10002, "zh_TW", ".", ",", "3;0", ",", 0, 9, "NT$", "TWD", 2, 0, 1,
     "yyyy/M/d", "yyyy'年'M'月'd'日'", "tt hh:mm:ss", "yyyy'年'M'月'", "/", ":", 0, "上午", "下午", 6, 0, 1,
     NAMES_ZH_DAYS, "週一|週二|週三|週四|週五|週六|週日", NAMES_CJK_MONTHS, NAMES_CJK_MONTHS},
    {0x0405, "cs", "CZ", "CSY", "CZE", "Czech", "Czech Republic", "čeština", "Česká republika",
     420, 1250, 852, 10029, "cs", ",", " ", "3;0", ";", 0, 9, "Kč", "CZK", 2, 3, 8,
     "d.M.yyyy", "d. MMMM yyyy", "H:mm:ss", "MMMM yyyy", ".", ":", 1, "dop.", "odp.", 0, 0, 1,
     "pondělí|úterý|středa|čtvrtek|pátek|sobota|neděle", "po|út|st|čt|pá|so|ne",
     "leden|únor|březen|duben|květen|červen|červenec|srpen|září|říjen|listopad|prosinec", "I|II|III|IV|V|VI|VII|VIII|IX|X|XI|XII"},
    {0x0406, "da", "DK", "DAN", "DNK", "Danish", "Denmark", "dansk", "Danmark",
     45, 1252, 850, 10000, "da", ",", ".", "3;0", ";", 0, 9, "kr.", "DKK", 2, 2, 12,
     "dd-MM-yyyy", "d. MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "-", ":", 1, "", "", 0, 2, 1,
     "mandag|tirsdag|onsdag|torsdag|fredag|lørdag|søndag", "man|tir|ons|tor|fre|lør|søn",
     "januar|februar|marts|april|maj|juni|juli|august|september|oktober|november|december", "jan|feb|mar|apr|maj|jun|jul|aug|sep|okt|nov|dec"},
    {0x0407, "de", "DE", "DEU", "DEU", "German", "Germany", "Deutsch", "Deutschland",
     49, 1252, 850, 10000, "de", ",", ".", "3;0", ";", 0, 9, "€", "EUR", 2, 3, 8,
     "dd.MM.yyyy", "dddd, d. MMMM yyyy", "HH:mm:ss", "MMMM yyyy", ".", ":", 1, "", "", 0, 2, 1,
     "Montag|Dienstag|Mittwoch|Donnerstag|Freitag|Samstag|Sonntag", "Mo|Di|Mi|Do|Fr|Sa|So",
     "Januar|Februar|März|April|Mai|Juni|Juli|August|September|Oktober|November|Dezember", "Jan|Feb|Mrz|Apr|Mai|Jun|Jul|Aug|Sep|Okt|Nov|Dez"},
    {0x0409, "en", "US", "ENU", "USA", "English", "United States", "English", "United States",
     1, 1252, 437, 10000, "en_US", ".", ",", "3;0", ",", 1, 1, "$", "USD", 2, 0, 0,
     "M/d/yyyy", "dddd, MMMM dd, yyyy", "h:mm:ss tt", "MMMM, yyyy", "/", ":", 0, "AM", "PM", 6, 0, 1,
     NAMES_EN_DAYS, NAMES_EN_ADAYS, NAMES_EN_MONTHS, NAMES_EN_AMONTHS},
    {0x040a, "es", "ES", "ESP", "ESP", "Spanish", "Spain", "Español", "España",
     34, 1252, 850, 10000, "es@collation=traditional", ",", ".", "3;0", ";", 0, 9, "€", "EUR", 2, 3, 8,
     "dd/MM/yyyy", "dddd, dd' de 'MMMM' de 'yyyy", "H:mm:ss", "MMMM' de 'yyyy", "/", ":", 1, "", "", 0, 0, 1,
     "lunes|martes|miércoles|jueves|viernes|sábado|domingo", "lun|mar|mié|jue|vie|sáb|dom",
     "enero|febrero|marzo|abril|mayo|junio|julio|agosto|septiembre|octubre|noviembre|diciembre", "ene|feb|mar|abr|may|jun|jul|ago|sep|oct|nov|dic"},
    {0x040b, "fi", "FI", "FIN", "FIN", "Finnish", "Finland", "suomi", "Suomi",
     358, 1252, 850, 10000, "fi", ",", " ", "3;0", ";", 0, 9, "€", "EUR", 2, 3, 8,
     "d.M.yyyy", "d. MMMM'ta 'yyyy", "H:mm:ss", "MMMM yyyy", ".", ":", 1, "", "", 0, 2, 1,
     "maanantai|tiistai|keskiviikko|torstai|perjantai|lauantai|sunnuntai", "ma|ti|ke|to|pe|la|su",
     "tammikuu|helmikuu|maaliskuu|huhtikuu|toukokuu|kesäkuu|heinäkuu|elokuu|syyskuu|lokakuu|marraskuu|joulukuu",
     "tammi|helmi|maalis|huhti|touko|kesä|heinä|elo|syys|loka|marras|joulu"},
    {0x040c, "fr", "FR", "FRA", "FRA", "French", "France", "français", "France",
     33, 1252, 850, 10000, "fr", ",", " ", "3;0", ";", 0, 9, "€", "EUR", 2, 3, 8,
     "dd/MM/yyyy", "dddd d MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "/", ":", 1, "", "", 0, 0, 1,
     "lundi|mardi|mercredi|jeudi|vendredi|samedi|dimanche", "lun.|mar.|mer.|jeu.|ven.|sam.|dim.",
     "janvier|février|mars|avril|mai|juin|juillet|août|septembre|octobre|novembre|décembre",
     "janv.|févr.|mars|avr.|mai|juin|juil.|août|sept.|oct.|nov.|déc."},
    {0x040e, "hu", "HU", "HUN", "HUN", "Hungarian", "Hungary", "magyar", "Magyarország",
     36, 1250, 852, 10029, "hu", ",", " ", "3;0", ";", 0, 9, "Ft", "HUF", 2, 3, 8,
     "yyyy.MM.dd.", "yyyy. MMMM d.", "H:mm:ss", "yyyy. MMMM", ".", ":", 1, "de.", "du.", 0, 0, 1,
     "hétfő|kedd|szerda|csütörtök|péntek|szombat|vasárnap", "H|K|Sze|Cs|P|Szo|V",
     "január|február|március|április|május|június|július|augusztus|szeptember|október|november|december",
     "jan.|febr.|márc.|ápr.|máj.|jún.|júl.|aug.|szept.|okt.|nov.|dec."},
    {0x0410, "it", "IT", "ITA", "ITA", "Italian", "Italy", "italiano", "Italia",
     39, 1252, 850, 10000, "it", ",", ".", "3;0", ";", 0, 9, "€", "EUR", 2, 2, 9,
     "dd/MM/yyyy", "dddd d MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "/", ":", 1, "", "", 0, 0, 1,
     "lunedì|martedì|mercoledì|giovedì|venerdì|sabato|domenica", "lun|mar|mer|gio|ven|sab|dom",
     "gennaio|febbraio|marzo|aprile|maggio|giugno|luglio|agosto|settembre|ottobre|novembre|dicembre",
     "gen|feb|mar|apr|mag|giu|lug|ago|set|ott|nov|dic"},
    {0x0411, "ja", "JP", "JPN", "JPN", "Japanese", "Japan", "日本語", "日本",
     81, 932, 932, 10001, "ja", ".", ",", "3;0", ",", 0, 9, "¥", "JPY", 0, 0, 1,
     "yyyy/MM/dd", "yyyy'年'M'月'd'日'", "H:mm:ss", "yyyy'年'M'月'", "/", ":", 1, "午前", "午後", 6, 0, 1,
     "月曜日|火曜日|水曜日|木曜日|金曜日|土曜日|日曜日", "月|火|水|木|金|土|日", NAMES_NUM_MONTHS, NAMES_NUM_MONTHS},
    {0x0412, "ko", "KR", "KOR", "KOR", "Korean", "Korea", "한국어", "대한민국",
     82, 949, 949, 10003, "ko", ".", ",", "3;0", ",", 0, 9, "₩", "KRW", 0, 0, 1,
     "yyyy-MM-dd", "yyyy'년' M'월' d'일' dddd", "tt h:mm:ss", "yyyy'년' M'월'", "-", ":", 0, "오전", "오후", 6, 0, 1,
     "월요일|화요일|수요일|목요일|금요일|토요일|일요일", "월|화|수|목|금|토|일", NAMES_KO_MONTHS, NAMES_KO_MONTHS},
    {0x0413, "nl", "NL", "NLD", "NLD", "Dutch", "Netherlands", "Nederlands", "Nederland",
     31, 1252, 850, 10000, "nl", ",", ".", "3;0", ";", 0, 9, "€", "EUR", 2, 2, 12,
     "d-M-yyyy", "dddd d MMMM yyyy", "H:mm:ss", "MMMM yyyy", "-", ":", 1, "", "", 0, 2, 1,
     "maandag|dinsdag|woensdag|donderdag|vrijdag|zaterdag|zondag", "ma|di|wo|do|vr|za|zo",
     "januari|februari|maart|april|mei|juni|juli|augustus|september|oktober|november|december",
     "jan|feb|mrt|apr|mei|jun|jul|aug|sep|okt|nov|dec"},
    {0x0414, "nb", "NO", "NOR", "NOR", "Norwegian (Bokmål)", "Norway", "norsk (bokmål)", "Norge",
     47, 1252, 850, 10000, "nb", ",", " ", "3;0", ";", 0, 9, "kr", "NOK", 2, 2, 12,
     "dd.MM.yyyy", "d. MMMM yyyy", "HH:mm:ss", "MMMM yyyy", ".", ":", 1, "", "", 0, 2, 1,
     NAMES_NB_DAYS, "ma|ti|on|to|fr|lø|sø",
     "januar|februar|mars|april|mai|juni|juli|august|september|oktober|november|desember", "jan|feb|mar|apr|mai|jun|jul|aug|sep|okt|nov|des"},
    {0x0415, "pl", "PL", "PLK", "POL", "Polish", "Poland", "polski", "Polska",
     48, 1250, 852, 10029, "pl", ",", " ", "3;0", ";", 0, 9, "zł", "PLN", 2, 3, 8,
     "yyyy-MM-dd", "d MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "-", ":", 1, "", "", 0, 0, 1,
     "poniedziałek|wtorek|środa|czwartek|piątek|sobota|niedziela", "pn.|wt.|śr.|cz.|pt.|so.|N",
     "styczeń|luty|marzec|kwiecień|maj|czerwiec|lipiec|sierpień|wrzesień|październik|listopad|grudzień",
     "sty|lut|mar|kwi|maj|cze|lip|sie|wrz|paź|lis|gru"},
    {0x0416, "pt", "BR", "PTB", "BRA", "Portuguese", "Brazil", "Português", "Brasil",
     55, 1252, 850, 10000, "pt", ",", ".", "3;0", ";", 0, 9, "R$", "BRL", 2, 2, 9,
     "dd/MM/yyyy", "dddd, d' de 'MMMM' de 'yyyy", "HH:mm:ss", "MMMM' de 'yyyy", "/", ":", 1, "", "", 6, 0, 1,
     NAMES_PT_DAYS, NAMES_PT_ADAYS, NAMES_PT_MONTHS, NAMES_PT_AMONTHS},
    {0x0419, "ru", "RU", "RUS", "RUS", "Russian", "Russia", "русский", "Россия",
     7, 1251, 866, 10007, "ru", ",", " ", "3;0", ";", 0, 9, "р.", "RUB", 2, 1, 5,
     "dd.MM.yyyy", "d MMMM yyyy 'г.'", "H:mm:ss", "MMMM yyyy 'г.'", ".", ":", 1, "", "", 0, 0, 1,
     "понедельник|вторник|среда|четверг|пятница|суббота|воскресенье", "Пн|Вт|Ср|Чт|Пт|Сб|Вс",
     "Январь|Февраль|Март|Апрель|Май|Июнь|Июль|Август|Сентябрь|Октябрь|Ноябрь|Декабрь",
     "янв|фев|мар|апр|май|июн|июл|авг|сен|окт|ноя|дек"},
    {0x041d, "sv", "SE", "SVE", "SWE", "Swedish", "Sweden", "svenska", "Sverige",
     46, 1252, 850, 10000, "sv", ",", " ", "3;0", ";", 0, 9, "kr", "SEK", 2, 3, 8,
     "yyyy-MM-dd", "'den 'd MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "-", ":", 1, "", "", 0, 2, 1,
     "måndag|tisdag|onsdag|torsdag|fredag|lördag|söndag", "mån|tis|ons|tors|fre|lör|sön",
     "januari|februari|mars|april|maj|juni|juli|augusti|september|oktober|november|december", "jan|feb|mar|apr|maj|jun|jul|aug|sep|okt|nov|dec"},
    {0x041e, "th", "TH", "THA", "THA", "Thai", "Thailand", "ไทย", "ไทย",
     66, 874, 874, 10021, "th", ".", ",", "3;0", ",", 0, 9, "฿", "THB", 2, 0, 1,
     "d/M/yyyy", "d MMMM yyyy", "H:mm:ss", "MMMM yyyy", "/", ":", 1, "AM", "PM", 6, 0, 7,
     "จันทร์|อังคาร|พุธ|พฤหัสบดี|ศุกร์|เสาร์|อาทิตย์", "จ.|อ.|พ.|พฤ.|ศ.|ส.|อา.",
     "มกราคม|กุมภาพันธ์|มีนาคม|เมษายน|พฤษภาคม|มิถุนายน|กรกฎาคม|สิงหาคม|กันยายน|ตุลาคม|พฤศจิกายน|ธันวาคม",
     "ม.ค.|ก.พ.|มี.ค.|เม.ย.|พ.ค.|มิ.ย.|ก.ค.|ส.ค.|ก.ย.|ต.ค.|พ.ย.|ธ.ค."},
    {0x0804, "zh", "CN", "CHS", "CHN", "Chinese (Simplified)", "People's Republic of China", "中文(简体)", "中华人民共和国",
     86, 936, 936, 10008, "zh", ".", ",", "3;0", ",", 0, 9, "¥", "CNY", 2, 0, 2,
     "yyyy/M/d", "yyyy'年'M'月'd'日'", "H:mm:ss", "yyyy'年'M'月'", "/", ":", 1, "上午", "下午", 0, 0, 1,
     NAMES_ZH_DAYS, "周一|周二|周三|周四|周五|周六|周日", NAMES_CJK_MONTHS, NAMES_NUM_MONTHS},
    {0x0809, "en", "GB", "ENG", "GBR", "English", "United Kingdom", "English", "United Kingdom",
     44, 1252, 850, 10000, "en_GB", ".", ",", "3;0", ",", 0, 9, "£", "GBP", 2, 0, 1,
     "dd/MM/yyyy", "dd MMMM yyyy", "HH:mm:ss", "MMMM yyyy", "/", ":", 1, "AM", "PM", 0, 2, 1,
     NAMES_EN_DAYS, NAMES_EN_ADAYS, NAMES_EN_MONTHS, NAMES_EN_AMONTHS},
    {0x0816, "pt", "PT", "PTG", "PRT", "Portuguese", "Portugal", "Português", "Portugal",
     351, 1252, 860, 10000, "pt_PT", ",", " ", "3;0", ";", 0, 9, "€", "EUR", 2, 3, 8,
     "dd-MM-yyyy", "dddd, d' de 'MMMM' de 'yyyy", "HH:mm:ss", "MMMM' de 'yyyy", "-", ":", 1, "", "", 6, 0, 1,
     NAMES_PT_DAYS, NAMES_PT_ADAYS, NAMES_PT_MONTHS, NAMES_PT_AMONTHS},
};
// clang-format on
