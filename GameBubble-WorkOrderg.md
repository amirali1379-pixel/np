# دستور کار اجرایی: ارتقای GameBubble و Pattern Memory (نسخه ۳)

ریپو `amirali1379-pixel/np`، شاخهٔ اجرایی و مرجع فعلی `validation/gamebubble-anchor-tick-only`. این سند فقط وضعیت همین شاخه را دنبال می‌کند؛ شاخهٔ `feat/np-gamebubble-full-coexistence` و داده/نتایج قبلی مبنای تغییرات این مرحله نیستند.

## ۰. قرارداد کار

1. تسک‌ها را به ترتیب `P0` و بعد `T0` تا `T13` انجام بده. هر تسک یک کامیت جدا. تا تست تسک سبز نشده، سراغ بعدی نرو.
2. قبل از هر تغییر، تابع را با نام پیدا کن. اگر کد با توضیح این سند فرق دارد، **متوقف شو و گزارش بده**؛ خودت حدس نزن.
3. هیچ‌کدام از Logic 0/1/2/3 نباید بدتر شود. تغییر مجاز در رفتار فقط: Fixهای صریح T1 تا T6 و قابلیت‌هایی که کلیدشان `2` است؛ فرمول پیش‌بینی Logic 0/1/2/3 تغییر نمی‌کند.
4. تغییر خارج از محدوده تسک، Refactor سلیقه‌ای و تغییر نام ممنوع.
5. مسیر Packet: بدون File I/O، Allocation، انتظار یا حلقه نامحدود.
6. مسیرها: سورس GameBubble در `dll/np/` و هدرها در `include/np/` است. نسخه‌های `np-c/` این فایل‌ها حذف شده‌اند و دوباره ساخته نشوند. بقیه ماژول‌های NP در GitHub هنوز در `np-c/` هستند.
7. تست اجرانشده را «موفق» ننویس.

## ۰.۱ قانون Build و تست (بر همه بخش‌ها مقدم)

**Build نهایی ویندوز را کاربر خودش روی سیستم محلی و در پایان کار می‌گیرد.** نداشتن Windows/MSVC دلیل توقف هیچ تسکی نیست. برای آن اجازه نگیر، منتظر نتیجه نمان و تکرارش نکن.

- تسک‌ها را پشت‌سرهم ادامه بده. فقط وقتی متوقف شو که کد با این سند فرق دارد یا تست خودت Fail شده و رفعش ممکن نیست.
- هر تست را طوری بنویس که **خودت بتوانی اجرا کنی**: Python یا C قابل‌حمل که با GCC در Linux اجرا شود. وابستگی‌های Win32 را با Stub کوچک در `tests/portable/` جدا کن. کد Production برای تست کپی نشود.
- یک فرمان همه را اجرا کند: `tests/run_portable.sh`، با خلاصه PASS/FAIL.
- اگر CI ویندوز در GitHub در دسترس است، نتیجه‌اش را بخوان و خطاها را خودت رفع کن.
- چیزی که فقط روی ویندوز قابل بررسی است را با برچسب `LOCAL-VERIFY` در یک فهرست جمع کن و کار را ادامه بده. آن را «موفق» ننویس.
- Trace واقعی را کاربر می‌دهد. تا وقتی نداده‌ای، با Trace مصنوعی تست کن، تکنیک‌ها Off بمانند و منتظر نمان.
- در پایان `tools/run_local_verify.ps1` تحویل بده: Build کامل x64 Release و همه تست‌های ویندوزی با یک اجرا، خروجی در یک فایل `local-verify.log`، و خط آخر `RESULT=PASS` یا `RESULT=FAIL`.
- در نسخهٔ بررسی‌شدهٔ این فایل، بخش مستقلی با عنوان `0.2` وجود ندارد. تا زمان افزودن متن رسمی آن، هیچ دستور یا معیار ساختگی به‌جای آن اجرا نمی‌شود؛ تست‌های قابل‌اجرا طبق 0.1 و وضعیتشان صریح ثبت می‌شود.

## وضعیت جاری — 2026-12-26

- مرجع اجرایی: همین شاخهٔ `validation/gamebubble-anchor-tick-only` و همین فایل. هیچ تغییر یا انتقالی به شاخهٔ `feat/np-gamebubble-full-coexistence` در این مرحله انجام نشده است.
- T2 از نظر مسیر کد Production **پیاده‌سازی شده اما تا پذیرش عملکردی خاموش است**: کلید EnableStableTickAnchor در Loader و تمام پروفایل‌های همراه پیش‌فرض 0 است؛ فعال‌سازی فقط با Opt-in صریح ممکن است. مسیر Tick فقط EligibleDeadlineUs را بازسازی می‌کند و NextArrivalUs و EnsemblePredIntervalUs را دست نمی‌زند. پذیرش عملکردی T2 همچنان BLOCKED است؛ نتیجهٔ noisy قبلی رد شده و بدون شواهد معتبر بهبود عملکرد، T2 را PASS اعلام نمی‌کنیم. هیچ فرمول Predictor در Logic 0/1/2/3 تغییر نکرده است.
- T3 تا T12 تکمیل شده‌اند؛ اتصال Production برای N1/N6، N2/N3، N4/N5/Memory Expert در Logic 2 و T12 Soft Blend/Drift Guard در کد وجود دارد. وضعیت هر قابلیت و قیدهای آن در بخش تسک مربوطه ثبت شده است.
- T13 هنوز **PENDING** است؛ هیچ قبولی عملکردی روی Sessionهای واقعی اعلام نشده. اصلاح هم‌ترازی Parser GBTR با `gbtr_tracker_accept()` در HEAD کد `e4cd1bdc7d060d5372d23563d46a3eb8bd6014b6` ثبت و CI آن سبز شد (۹۰ تست). سپس اعتبارسنجی عددی fail-closed گزارش Pattern Memory اضافه شد؛ دو تست منفی NaN در Aggregate و Node غیرقابل‌ارتقا در HEAD کد `30520a1a385df4dc6687a822a4d0a2e27f04b379` قرار گرفتند. CI این HEAD سبز شد: Pattern Memory run `51842087994` و Logic 3 run `51842088022` تمام Jobها را با success تمام کردند؛ Python `92 tests, OK (skipped=3)`، Windows Golden چهار Logic، Portable GCC، MSVC Regression، Inventory و Include/staging همگی PASS شدند. هیچ تغییری در Production یا فرمول Logicها انجام نشد. مستندات در HEAD `b1a0f63006aaa7b78910871d513ec91ec6226264` به‌روز شد و CI تکراری آن نیز سبز است: Pattern Memory run `51842321768` و Logic 3 run `51842321852`؛ Python `92 tests, OK (skipped=3)` و همهٔ Jobها PASS. برای ۹ شناسهٔ PatternMemory، N1..N6، MemoryExpert و SoftBlend، ماتریس Off/Shadow/Active تولیدی وجود دارد؛ کیفیت PatternMemory علاوه بر Replay تولیدی، با گزارش مستقل gbmem-replay-v1، Traceهای Train/Test و baseline sidecarهای واقعی Production سنجیده می‌شود. هر Session آزمون باید هر ۸ گروه Logic×Direction را داشته باشد. DriftGuard Boolean است و Predictor مستقل سه‌حالته نیست؛ معیار ۱۶/۲۵۶ آن در T12 باقی می‌ماند.
- قیدهای T13: N2 فقط Window؛ N3 فقط Spin-End؛ PatternMemory و SoftBlend فقط Deadline. N3 و SoftBlend باید Spin Poll coverage را حفظ کنند و Active time/p95 را بدون Regression بهبود دهند. Active هیچ تکنیکی حق تغییر Spin mode یا forecast availability را ندارد. PatternMemory Active باید در Replay تولیدی واقعاً Deadline را تغییر دهد، نه اینکه صرفاً گزارش GBPM موفق باشد. فقط Prefix-nodeهای واجد شرایط promote می‌شوند؛ Nodeهای غیرمجاز Unpromoted می‌مانند و حداقل یک Node واجد شرایط لازم است.
- گزارش GBPM باید Hash و ترتیب دقیق Traceهای Train/Test را با Manifest تطبیق دهد؛ برای هر held-out trace باینری دقیقاً یک baseline sidecar لازم است و Hash آن sidecar نیز در گزارش ثبت و با Manifest تطبیق داده می‌شود. هر بسته در sidecar دقیقاً یک ردیف دارد که Logic انتخاب‌شدهٔ همان جهت را ثبت می‌کند؛ پوشش هر ۸ گروه Logic×Direction باید در مجموع Sessionهای held-out کامل باشد و Gateهای Aggregate گزارش آن را fail-closed بررسی می‌کنند. Duplicate content در Train/Test یا baseline sidecarهای ناسازگار رد می‌شود.
- آخرین CI کاملِ سبز پیش از سخت‌سازی GBTR روی HEAD `969f440760f7772abebc7870246c05c334dffaff` است: Logic 3 run `51838175404` و Pattern Memory run `51838175304` هر دو تمام Jobها را با `success` تمام کردند؛ Python suite برابر `85 tests, OK (skipped=3)`، Windows Golden چهار Logic، MSVC regressions، Portable GCC، DNS bridge و Local-layout include/staging موفق شدند. این نتیجه به کد GBTR validation بعدی تعمیم داده نمی‌شود. سابقهٔ CIهای قدیمی‌تر در یادداشت‌های پایین‌تر حفظ شده است.
- CI سبز پیشین روی HEAD کد `8d577e91f80ab4efee2178d9fa066ad4137ed11f` نیز: Logic 3 run `51837214166` و Pattern Memory run `51837214161` هر دو با تمام Jobها `success` شدند. Logic 3: Portable GCC `PASS=34 FAIL=0`، DNS bridge compile، Local-layout include/staging و MSVC GameBubble regressions موفق. Pattern Memory: Inventory gate، Windows Golden و Python موفق؛ Python `81 tests, OK (skipped=3)`. تست رد چند Logic برای یک packet در baseline sidecar نیز در همین ۸۱ تست پاس شد.
- CI پیشین روی HEAD `60ff781c299a65651366d4e80af4d0b3e0856cde` تعداد ۸۰ تست را اجرا کرد و ۵ تست Harness شکست خوردند: Fixture مربوط به SoftBlend به‌اشتباه Logic 2 غیرمجاز را تغییر می‌داد و ترتیب Validation، Duplicate Trace را پشت خطای تعداد sidecar پنهان می‌کرد. این‌ها به منطق Production Predictor مربوط نبودند. اصلاح‌ها در `0a67ee5` و `7b70ca3` ثبت شدند؛ متن خطای GBPM نیز در `869d7e2` دقیق شد. تغییر آزمایشی چهار baseline row برای هر packet پس از بررسی مسیر واقعی `WdnpGameBubbleOnCapturePacket` رد شد؛ Writer تولیدی یک ردیف per-packet با Logic انتخاب‌شده می‌نویسد، بنابراین قرارداد صحیح در `e3ea2fa` و Fixtureهای متناظر برگشت داده شد.
- آخرین تست کامل سبز قبل از این اصلاحات، HEAD `3c51df0c837422ba7d860f1ba62c845c0b945f5d`: Pattern Memory run `51835963990` با هر سه Job سبز و Python `77 tests, OK (skipped=3)` کامل شد؛ Logic 3 run `51835963991` Portable GCC را PASS کرده بود. این نتیجه جای CI HEAD فعلی را نمی‌گیرد.
- آخرین جفت Workflow کاملاً سبز قابل استناد روی HEAD `859ac1df0cfedfb53d0d4b27a3b847c071da1b16`: Logic 3 run `51835212447` و Pattern Memory run `51835212430` هر دو `success` شدند؛ Portable `PASS=34 FAIL=0` و Python `67 tests, OK (skipped=3)`. این اجرا پیش از اصلاحات اخیر مربوط به PatternMemory Active deadline، baseline sidecar provenance و جلوگیری از Spin suppression است؛ جای CI HEAD فعلی را نمی‌گیرد.
- Build کامل DLL با چیدمان محلی کاربر همچنان `LOCAL-VERIFY` است. CI فقط Inventory gate، syntax/staging و تست‌های مستقل را بررسی می‌کند و Build کامل پروژهٔ محلی را اثبات نمی‌کند.
- پیشرفت چک‌لیست اصلی: ۱۳ از ۱۵ مورد (۸۶٫۷٪)؛ T2 مسدود و T13 باقی است. این درصد فقط شمارش وضعیت تسک‌هاست، نه درصد قبولی عملکردی.

## یادداشت تاریخی: اصلاح تست‌های T6 در HEAD `43a0ce8b7133012b9aa7eb022ba75331954bf122` (جایگزین‌شده)

این بخش وضعیت میانی را ثبت می‌کند. Drop gate، تست پنج Retry، اتصال Config decay و Windows Golden بعداً تکمیل شدند؛ وضعیت معتبر نهایی در بخش «ثبت اجرای T6 — تکمیل و اعتبارسنجی» آمده است.

---

## یادداشت تاریخی: بازبینی پس از T5 در HEAD `84c2c9fd37d90fe87d4f5b9518ff47749e0268c4` (موارد رفع‌شده)

خطاهای زیر مربوط به یک HEAD آزمایشی قدیمی‌اند و نباید به‌عنوان وضعیت فعلی خوانده شوند. Merge identity، Prefix/Suffix fixtures، Legacy v4 fixture و تست‌های CI در مراحل بعد اصلاح شدند؛ Workflowهای فعلی T6 سبز هستند.
### جزئیات Failهای تاریخی HEAD `84c2c9fd37d90fe87d4f5b9518ff47749e0268c4`

این یادداشت وضعیت واقعی آخرین CI را جایگزین ادعای قبولی قبلی نمی‌کند؛ آن را محدود و دقیق می‌کند:

- در آن HEAD تاریخی، Pattern Memory run `51798031709` و Logic 3 run `51798031680` هر دو Fail شده بودند؛ این Failها با اصلاحات بعدی T5/T6 بسته شدند و وضعیت فعلی نیستند.
- در Pattern Memory، ۳ Fail و ۱ Error در Python ثبت شده: Merge تستی بدون Trace identity، Prefix replay، Suffix fallback و Error مربوط به Merge decay. Windows Golden نیز در تست C، Loader نسخهٔ v4 را رد کرده است (`test_load_fail_closed_logic_masks_reload_and_concurrency`, line 401).
- در Portable Logic 3، Safety assertion سناریوی noisy با MAE مرجع `1485.56` در برابر `1487.44` شکست خورده است. چون مقایسهٔ فایل‌ها از آخرین مبنای سبز `f562341` تا HEAD فعلی فقط فایل‌های Python/تست را نشان می‌دهد و هیچ فایل Predictor C را تغییر نداده، این Fail را فعلاً به T5 نسبت نمی‌دهیم؛ باید با اجرای مجدد مبنای سبز و HEAD در همان Workflow تشخیص داده شود.
- بنابراین وضعیت T5 در این HEAD **قبولی نهایی ندارد**؛ برچسب «CI سبز» در ردیف T5 تا رفع موارد بالا معتبر نیست. T3/T4 نیز به‌دلیل وابستگی به این Branch، فعلاً فقط «پیاده‌سازی‌شده، نیازمند CI سبز مجدد» محسوب می‌شوند.
- تا این ثبت، هیچ تغییری در فرمول پیش‌بینی Logic 0/1/2/3 انجام نشده است. هر اصلاح بعدی باید در لایهٔ فایل/Trainer/Memory باشد و تست Regression موجود را حفظ کند.

### خطاهای آن HEAD (تاریخی؛ دیگر باز نیستند)

1. **Legacy v4 C loader:** قالب واقعی v4 را از سازندهٔ fixture و تاریخچهٔ Format استخراج کن؛ اندازهٔ Node را حدس نزن. Loader باید CRC را روی بایت‌های دقیق فایل قدیمی حساب کند و بعد فیلدهای افزوده را صفر کند.
2. **Merge identity:** تست‌های Merge باید Trace hash واقعی داشته باشند یا مسیر Merge بدون هویت را صریحاً رد کنند؛ شرط Idempotence را حذف نکن و Hash ساختگی نساز.
3. **Prefix/Suffix replay:** حالت CurrentNode و انتخاب Eligible را با ترتیب واقعی C Runtime تطبیق بده؛ برای پاس‌کردن تست، Assertion یا eligibility را شل نکن.
4. **Logic 3 noisy:** اجرای مبنای `f562341` و HEAD در محیط و فرمان یکسان لازم است؛ تا آن زمان علت را به کد Memory یا Logic 3 نسبت نده.
5. بعد از هر اصلاح، همین جدول، SHA، شناسهٔ CI و وضعیت دقیق هر Job به‌روزرسانی شود. هیچ موردی با صرفاً سبز بودن Job دیگر، PASS اعلام نشود.

---
## وضعیت اجرا و گزارش پیشرفت — 2026-12-25

| بخش | وضعیت | مدرک |
|---|---|---|
| P0 — مسیرهای فایل و Build gate | تکمیل‌شده در سطح GitHub | مسیرهای GameBubble به `dll/np/` و هدرها به `include/np/` منتقل شده‌اند؛ تست Local-layout و Inventory در CI اجرا شده است. Build کامل DLL به‌علت ۳۶ فایل محلیِ خارج از Snapshot گیت‌هاب قابل تولید نیست و در `LOCAL-VERIFY` باقی می‌ماند. |
| T0 — Replay تولیدی GBTR | تکمیل‌شده | `tests/gamebubble_replay_all.c` از کد Production لینک می‌شود؛ ساعت مجازی، اجرای Tick و خروجی CSV اضافه شده‌اند. Replay دو بار برای هر Logic اجرا و Byte-identical بودن خروجی بررسی می‌شود. |
| T1 — Idle gap | تکمیل‌شده | ثبت Tail/Error/Jitter/Calibration نمونهٔ idle-gap از آمار خطا کنار گذاشته شد؛ شمارش Armed Hit/Miss دست‌نخورده است. تست ۳۰ Packet + وقفه ۲s + ۱۰ Packet در CI سبز شد. کامیت: `817c201`. |
| T2 — Anchor/Deadline shift | مسیر Production موجود؛ تا پذیرش عملکردی پیش‌فرض خاموش؛ پذیرش BLOCKED | کلید EnableStableTickAnchor در Loader و پروفایل‌های همراه پیش‌فرض 0 است؛ فعال‌سازی فقط با Opt-in صریح. تابع Anchor فقط EligibleDeadlineUs را بازسازی می‌کند. نتیجهٔ noisy قبلی همچنان مانع PASS عملکردی است؛ فرمول Predictor تغییر نکرده است. |
| T3 — Cache پس از Eviction | تکمیل‌شده؛ CI سبز | پس از Eviction، Cacheهای TX/RX و کمینهٔ کلی Deadline از Flowهای فعال دوباره محاسبه می‌شوند. تست Production-linked پنجرهٔ Probe را پر می‌کند، Flow خارج از پنجره را نگه می‌دارد و هر سه Cache را بعد از Eviction بررسی می‌کند. |
| T4 — آموزش کل Stream | تکمیل‌شده؛ همراه T5 اعتبارسنجی شد | آموزش از تمام Startهای Stream، شمارش Blockهای ۱۰ثانیه‌ای، دو Pass با SQLite موقت و Prune پس از شمارش کامل؛ سقف 4096 برای هر جهت و Parent closure. تست 60s، High-cardinality، Tie/Depth و Merge سبز هستند. |
| T5 — GBPM v6 و Suffix Link | تکمیل‌شده در validation branch؛ CI سبز | v6 با سه فیلد جدید؛ Loader v4/v5 با SuffixLink=0؛ Backup پیش از Atomic Publish؛ Suffix fallback؛ Cooldown سی‌ودو Packet؛ برابری Bucketهای C/Python. تست‌های C و Python سبز هستند. |
| T6 — کیفیت داده و Merge | تکمیل‌شده در validation branch؛ CI سبز | دوخوشه‌ای، Decay قابل تنظیم، Drop gate بیش از ۱٪، SHA256 idempotence و پنج Retry بدون تغییر DB؛ Config→C Trainer→Python CLI. Pattern Memory و Logic 3 CI سبز. |
| T7 — Golden چهار Logic | تکمیل‌شده؛ CI سبز | Baseline ثابت T6=`7b7f097`; مقایسهٔ تمام بایت‌های `WDNP_GB_FLOW` به‌علاوه Forecast/Deadline/Confidence/Telemetry؛ Pattern Memory Off و Counter اختصاصی Logic 2. Workflowهای `51807737291` و `51807737286` روی HEAD `d635bec5` هر دو سبز؛ Windows Golden، Python Windows و wrapper همگی PASS. |
| T8 — زیرساخت کلیدها | تکمیل‌شده در validation branch؛ CI سبز | ۱۲ کلید N1..N6 برای IN/OUT با پیش‌فرض ۰ و Validator بازهٔ ۰..۲؛ بیت‌های ۲۲..۲۸ برای Disable Mask؛ سه INI نمونه به‌روزرسانی شدند. هیچ Expert یا مسیر Packet فعال نشده است. هر دو Workflow `51808567796` و `51808567950` سبز؛ Portable C config validation، MSVC config compile، Logic 2 isolation و Golden چهار Logic PASS. |
| T9 — N1 Kalman و N6 Conditional | تکمیل‌شده؛ اتصال Production در T11 | Header خالص، State جداگانهٔ TX/RX داخل Flow، Reset جهتی، IMM سه‌مدلی N1، جدول ۱۶×۵ N6، warm-up هشت نمونه و تست GCC/MSVC. جزئیات اتصال، معیار ۶۴ نمونه‌ای و CI جدید در T11 ثبت شده است. |
| T10 — N2 Conformal و N3 Hazard | N3 production cache/Spin Poll و N2 production Capture/Schedule سبز؛ Build کامل DLL = LOCAL-VERIFY | N2 دو محل Schedule مشخص دارد. برای N3، شروع Spin و سقف Lead فعلی بدون تغییر می‌ماند؛ q10 فقط Shadow telemetry است. در Active فقط پایان Spin کوتاه می‌شود: `end = max(deadline, min(current_end, LastArrival + q90))`. بنابراین پایان هرگز قبل از Deadline نمی‌رود و شروع Spin هرگز جلوتر نمی‌آید. جزئیات مالکیت Flow و انتشار Cache باید با Flow صاحب earliest directional deadline سازگار باشد. |
| T11 — اتصال N1/N6 و تکمیل Expertهای Logic 2 | تکمیل‌شده در validation branch؛ CI سبز | N1/N6 در Logic 1/3 با ۶۴ نمونهٔ paired و بهبود EWMA حداقل ۵٪؛ Logic 3 همچنان تابع Gate موجود است. در Logic 2، Candidateهای N1/N6 به Slotهای 20/21 افزوده شدند؛ Memory در Slot 19 و Fixed-Share/Union ظرفیت 22 دارند. N4، Fixed-Share و Memory Expert موجود حفظ شدند. |
| T12 — Soft Blend و Drift Guard | تکمیل‌شده؛ Portable GCC، MSVC Regression/syntax، Windows Golden و Pattern Memory CI سبز | Blend فقط Deadline در Logic 0/1/3؛ Drift Guard با ۱۶ نمونهٔ paired و Shadow دقیقاً ۲۵۶ Packet؛ State در Manager table مستقل از Flow؛ Status JSON و Config validation تست شده‌اند. |
| T13 — پذیرش نهایی و تحویل | Harness GBTR و گزارش Pattern Memory سخت‌سازی شده؛ HEAD کد `de0ac63` CI سبز؛ Python ۹۳ تست با ۳ Skip. Sessionهای واقعی PENDING | Parser GBTR v1 با سیاست timestamp tracker هماهنگ است؛ اعداد P50/P95 باید finite و non-negative و شمارنده‌ها integer معتبر باشند؛ NaN در Aggregate/Unpromoted Node و min_samples اعشاری رد می‌شود. Golden چهار Logic، Portable GCC، MSVC Regression، Inventory و Include/staging PASS. Full DLL و Runtime واقعی Windows هنوز LOCAL-VERIFY هستند. |

### جزئیات T1

- تغییر فقط در مسیرهای ثبت خطا/کالیبراسیون انجام شد؛ فرمول پیش‌بینی و زمان‌بندی Logic 0/1/2/3 تغییر داده نشد.
- تست قابل‌حمل: `--self-test-idle-gap-error-guard`.
- نتیجهٔ CI در کامیت `817c201`: سبز.
- Build کامل MSVC x64 و اجرای Runtime واقعی روی Windows همچنان `LOCAL-VERIFY` است.

### یافتهٔ مهم برای T2

- در کد فعلی `dll/np/windivert_np_gamebubble.c`، تابع `npgb_update_flow_schedule_locked` بلوک L3 residual-sigma را برای TX و RX و فقط در `model_logic == 3` اجرا می‌کند.
- در `windivert_np_gamebubble_logic2.inc`، تابع `npgb_update_flow_schedule_l2_locked` بلوک L3 residual-sigma را برای مسیر Logic 3 نیز دارد؛ برای Logic 2، empirical offset وابسته به `WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE` را اعمال می‌کند. پس از آن، `WdnpGameBubbleOnPacketLogic2Post` برای Logic 2، `npgb_l2_apply_sigma_deadline` را اجرا می‌کند که Sigma جداگانهٔ L2 و ماسک `WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT` را بررسی می‌کند.
- بنابراین وجود L3-sigma در Scheduler مشترک قطعی است؛ عبارت قبلی Work Order که آن را انکار می‌کرد اشتباه بود و با این اصلاح جایگزین شد. وجود بلوک‌های مشابه در Scheduler اختصاصی L2 به‌تنهایی مجوز حذف یا ادغام آن‌ها نیست؛ مسیر فراخوانی و selector باید بررسی شود تا هیچ Shift دوبار اعمال یا حذف نشود.
- تصحیح بازبینی کد در HEAD فعلی: `WdnpGameBubbleTick` از `npgb_apply_tick_anchor_deadline` استفاده می‌کند. این تابع فقط `EligibleDeadlineUs` را می‌نویسد و `NextArrivalUs` و `EnsemblePredIntervalUs` را تغییر نمی‌دهد. برای Logic 3، residual-sigma با State همان جهت اعمال می‌شود؛ برای Logic 2، ابتدا empirical offset در صورت فعال بودن N5 و سپس L2 sigma در صورت فعال بودن bit 15، با Config مؤثر خصوصی Logic 2 اعمال می‌شود؛ Logic 0/1 Shift اضافه نمی‌گیرند. مسیرهای Scheduler اصلی دست‌نخورده‌اند و ترتیبشان جابه‌جا نشده است.
- آزمایش T2 در کامیت `cf97e47572f0694948736e7a0fecaa52aa8f23ea` رد شد و تغییرات آن بازگردانده شد. در سناریوی noisy، `MAE=1485.56/1487.44µs` (L1/L3؛ اختلاف `+1.88µs`) و `coverage=65.00/65.88%`، `early=33.72/32.84%`، `late=0/0%` ثبت شد؛ سقف MAE مجاز `1487.04556µs` بود و L3 به‌اندازهٔ `0.39444µs` از آن عبور کرد. اجرای چند sweep دیگر نیز برای L3 Coverageهای متفاوت و گاهی افت Safety ثبت کرده است.
- برای رفع نقص اندازه‌گیری Spin، Replay تولیدی اکنون `WdnpGameBubbleGetSpinPollDecisionEx` را با ساعت مجازی و نمونه‌برداری 100µs فراخوانی می‌کند. `SpinMode=FULL` فقط به‌صورت override تستی و پس از Init اعمال می‌شود؛ API flags فقط دور هر Query روشن‌اند و هیچ Spin worker یا تغییر Config/پیش‌بینی production ایجاد نمی‌شود. `prearrival_coverage_pct` درصد Forecast intervalهایی است که حداقل یک نمونهٔ Spin فعال پیش از Arrival دارند؛ `spin_poll_active_us_forecast` مجموع مدت فعال بودن Poll در همان intervalهاست؛ `p95_interval_us` صدک 95 مدت هر interval است.
- اندازه‌گیری اولیهٔ Spin که زمان را بین Flowهای یک جهت مشترک می‌کرد، برای تصمیم T2 معتبر نبود و با اندازه‌گیری per-Flow جایگزین شد. اعداد اولیه فقط در تاریخچهٔ CI باقی می‌مانند و نباید مبنای ارزیابی باشند.
- اندازه‌گیری per-Flow روی دو GBTR Session یکسان، هر جهت 2502 Forecast interval: OUT، Logic 1 → Logic 3: Coverage=`94.32% → 93.53%` (`-0.79pp`)، Spin Poll active=`19,910,400 → 21,358,200µs` (`+1,447,800µs`)، p95=`16,100 → 16,100µs`. IN: Coverage=`94.48% → 93.21%` (`-1.27pp`)، Spin Poll active=`21,306,200 → 22,521,200µs` (`+1,215,000µs`)، p95=`16,100 → 16,100µs`. این مقایسهٔ Logic 1/3 در وضعیت فعلی پس از Rollback T2 است، نه نتیجهٔ اعمال Shift آزمایشی؛ مشاهده است و معیار قبولی تازه‌ای تعریف نمی‌کند.
- در همان GBTR، MAE برابر `11,133.22µs` (L1) و `10,941.25µs` (L3)، Hit-in-window برابر `99.28% → 99.76%` بود. این دو عدد متعلق به Replay دو Session هستند و نباید با سناریوی noisy پنج‌گانه یکی گرفته شوند. `estimated_spin_us` همچنان فقط proxy است؛ معیار جدید از Poll production گرفته شده است. T2 به‌دلیل Regression در noisy همچنان BLOCKED می‌ماند؛ هیچ Shift دوباره اعمال نمی‌شود.
- تغییر آزمایشی T2 و تست موقت آن در کامیت بازگردانی حذف شده‌اند. وضعیت T2 عمداً BLOCKED است؛ هیچ ادعای قبولی برای آن وجود ندارد.

### بازبینی واقعی کد T2 و تفکیک پیاده‌سازی از پذیرش — 2026-12-26

- بازبینی مستقیم فایل‌های شاخه نشان داد پیاده‌سازی محدود Anchor از قبل در Production موجود است؛ نقطهٔ ورود `WdnpGameBubbleTick` و تابع `npgb_apply_tick_anchor_deadline` است. بنابراین ادعای قبلیِ این سند مبنی بر بازنویسی `NextArrivalUs` و `EnsemblePredIntervalUs` با کد فعلی منطبق نبود و اصلاح شد.
- ترتیب واقعی مسیرها در HEAD فعلی:
  - Logic 0/1: Anchor هیچ residual/empirical Shift اختصاصی اضافه نمی‌کند.
  - Logic 3: Deadline پایهٔ cadence با residual-sigma همان Regime و همان جهت تبدیل می‌شود.
  - Logic 2: Config خصوصی حاصل از `npgb_l2_make_effective_config` استفاده می‌شود؛ N5 empirical offset در صورت روشن بودن bit مربوط اعمال می‌شود و بعد L2 residual-sigma در صورت خاموش نبودن bit 15 اعمال می‌شود. مقادیر پیش‌فرض خصوصی L2 نیز از همان سازندهٔ واقعی Config می‌آیند، نه از ثابت‌های جدید.
- Tick فقط فیلد `TxEligibleDeadlineUs` یا `RxEligibleDeadlineUs` را تغییر می‌دهد؛ `Tx/RxNextArrivalUs` و `Tx/RxEnsemblePredIntervalUs` دست‌نخورده‌اند. Flow دارای Memory Override فعال نیز از Anchor کنار گذاشته می‌شود.
- Schedulerهای Packet تغییر داده نشدند؛ به‌خصوص ترتیب فعلی L3/Empirical/Memory/L2-sigma جابه‌جا یا به مسیر مشترک حدسی منتقل نشد. این نکته مانع تکرار Regression کامیت آزمایشی `cf97e475` است.
- تست موجود `--self-test-tick-anchor-shift` State داخلی Flow را بعد از Warm-up مقداردهی مستقیم می‌کند؛ این فقط یک Contract check محدود برای محاسبهٔ Shift است، نه تست واقعی یادگیری از ترافیک و نه مدرک بهبود CS2/Valorant. بنا به درخواست، تست مصنوعی جدید یا Fixture ساختگی برای اعلام قبولی اضافه نشد.
- نتیجه: **T2 implementation موجود/قابل‌ردیابی است؛ T2 performance acceptance همچنان BLOCKED** تا معیارهای قبلی با دادهٔ معتبر و بدون Regression تأیید شوند. هیچ Predictor math یا رفتار Logic 0/1/2/3 تغییر داده نشد.
### تاریخچهٔ کارهای این مرحله

- `8646f24` / `88d12df` / `d33efe4` / `9e50229`: Replay تولیدی، Stubهای قابل‌حمل و Baseline.
- `817c201`: Fix مربوط به T1.
- کامیت‌های آزمایشی T2 پس از مشاهدهٔ Regression بازگردانده شدند و نباید مبنای انتشار باشند.

---

## ۱. نقشه کد

| بخش | محل |
|---|---|
| Capture | `WdnpGameBubbleOnCapturePacket`: Trace → `WdnpGbMemoryObserve` → `OnPacket` |
| Logic 0 | `WdnpGameBubbleOnPacketPre64641ad` (`windivert_np_gamebubble.c:5066`) |
| Logic 1/3 | `WdnpGameBubbleOnPacketPost64641ad` (`:3861`) |
| Logic 2 | `windivert_np_gamebubble_logic2.inc`: `...OnPacketLogic2` (`:2657`)، `...Logic2Post` (`:1284`) |
| Schedule | `npgb_update_flow_schedule_locked` (`.c:2848`)، `..._l2_locked` (`.inc:1081`) |
| Tick | `WdnpGameBubbleTick` (`.c:6451`) |
| Memory | `windivert_np_gamebubble_memory.c/.h`، `tools/gbmem_format.py`، `tools/gbmem_rebuild.py` |
| Config | `windivert_np_config.h` (ساختار)، `.c` (پیش‌فرض حدود خط 527، Load حدود 1831)، `windivert_np_config_validation.h` (حدود 146 تا 190) |

کانفیگ کاربر: IN=Logic 0، OUT=Logic 3، Anchor روشن، `SpinMode=2`، Tail Lead خروجی روشن، `L3DeadlineSigmaKPermille=180`.

## P0: سبز کردن تست‌ها بعد از جابه‌جایی فایل‌ها

کامیت `5093cbd` فایل‌ها را جابه‌جا کرد ولی تست‌ها هنوز مسیر قدیمی را می‌خوانند. الان Fail می‌شوند: `test_np_layout_sync`، `check_gamebubble_cake_accounting.py`، `check_gamebubble_capture_timestamp.py`، `check_gamebubble_logic2_isolation.py`.

- تست‌ها و اسکریپت‌های `.ps1` مسیر `dll/np` و `include/np` را بخوانند.
- `tools/sync_np_layout.py` و تست Mirror برای فایل‌های جابه‌جاشده حذف شود.
- `tools/build/build_win_divert.ps1` با چیدمان جدید Build موفق بدهد.
- چهار اصلاح Trainer (سقف حجم در همه مسیرها، حذف فقط فایل‌های خودی، ثبت خروج‌های زودهنگام، Timeout برابر 300s) در کد دیده می‌شوند؛ دوباره ننویس؛ تست ویندوزی آن‌ها در `LOCAL-VERIFY` ثبت شود.

قبولی: همه تست‌های قابل‌اجرا توسط خودت سبز. Build کامل MSVC در `LOCAL-VERIFY` ثبت شود و مانع T0 نیست.

## T0: ابزار سنجش (بدون تغییر رفتار)

فایل جدید `tests/gamebubble_replay_all.c` بر پایه `gamebubble_logic3_replay_test.c`:

- ورودی: فایل‌های GBTR، کانفیگ، انتخاب Logic هر جهت.
- همان کد Production را Link کند. `WdnpNowUs/WdnpNowMs` را خود تست با ساعت مجازی تعریف کند. `WdnpGameBubbleTick` هر 1ms مجازی صدا زده شود.
- خروجی CSV برای هر Packet: `session,flow,dir,logic,pos_in_burst,actual_interval_us,next_arrival_us,eligible_deadline_us,window_us`.
- اسکریپت خلاصه: MAE، p50/p95/p99، درصد Hit داخل Window، False Arm، مجموع زمان Spin تخمینی، زمان پردازش p99.
- Traceهای خام را جداگانه Backup کن (آموزش آن‌ها را پاک می‌کند). حداقل ۲ Session آزمون که هرگز در آموزش نیستند.

قبولی: دو اجرای پشت‌سرهم خروجی Byte-identical بدهند. خروجی مبنا ذخیره شود.

## T1: وقفه بیکاری نباید خطا حساب شود

محل‌ها (همه در همان تابعی که `idle_gap` محاسبه شده):

| مسیر | Tail record | PreArmJitter |
|---|---|---|
| Post TX / RX | `.c:4066` / `.c:4597` | `.c:4144` / `.c:4661` |
| Pre TX / RX | `.c:5193` / `.c:5611` | `.c:5247` / `.c:5665` |
| L2 TX / RX | `.inc:1534` / `.inc:2147` | `.inc:1607` / `.inc:2220` |

تغییر: شرط `!idle_gap &&` به ثبت Tail، ثبت `PredErrEwma/PredErrSum`، `PreArm/PostArmJitter` و Calibration همان نمونه اضافه شود. شمارش Armed Hit/Miss تغییر نکند.

تست: ۳۰ Packet با فاصله 8000µs، وقفه 2s، ۱۰ Packet دیگر. انتظار: هیچ عنصر `TxTailErrorUs` بزرگ‌تر از 1,000,000 نباشد. قبل از Fix باید Fail شود.

## T2: Anchor نباید Shift را پاک کند

محل: `WdnpGameBubbleTick`، بلوک `if (do_anchor)`. الان `NextArrivalUs`، `EnsemblePredIntervalUs` و `EligibleDeadlineUs` را بازنویسی می‌کند.

تغییر (پس از تکمیل بررسی مسیرها؛ نه با انتقال کورکورانه):

1. برای هر Selector و هر جهت، ترتیب واقعی Transformهای Deadline از مسیر OnPacket تا Publish مستند شود: Logic 0/1 بدون Shiftهای اختصاصی این بخش؛ Logic 2 با empirical offset در صورت فعال بودن Bit مربوط و سپس L2 sigma در صورت فعال بودن ماسک؛ Logic 3 با L3 residual-sigma. تفاوت مسیر Scheduler مشترک و Scheduler اختصاصی Logic 2 باید حفظ شود.
2. Anchor فقط `EligibleDeadlineUs` را با همان Transformهای معتبر برای Selector/جهت مربوط به‌روزرسانی کند. `NextArrivalUs` و `EnsemblePredIntervalUs` نباید تغییر کنند. از اجرای دوبارهٔ L2 sigma یا اعمال L2 empirical offset روی Selector دیگر جلوگیری شود.
3. اگر طراحی یک تابع مشترک انتخاب شد، ورودی‌ها باید از Selector، جهت، State و ماسک واقعی همان Flow گرفته شوند؛ تابع مشترک باید معادل دقیق ترتیب فعلی باشد و هیچ ثابت یا مقدار جایگزین حدسی نداشته باشد. ابتدا تست برابری خروجی Schedule قبل/بعد برای همه Selectorها و جهت‌ها لازم است.

تست‌ها:
- Anchor برای Logic 3 با residual variance غیرصفر: Deadline نهایی باید Shift معتبر را حفظ کند و `NextArrivalUs/EnsemblePredIntervalUs` دقیقاً بدون تغییر بمانند.
- Logic 2: با Bit و ماسک‌های مربوط روشن/خاموش، اثبات شود empirical offset و L2 sigma هرکدام دقیقاً یک‌بار یا مطابق رفتار فعلی صفر بار اعمال می‌شوند.
- Logic 0/1: Anchor نباید Shift جدیدی وارد کند.
- Replay کامل T0 برای هر چهار Logic و هر دو جهت؛ هیچ معیار Logic نباید بدتر شود. در صورت Regression، تغییر رد و T2 مسدود می‌ماند.

## T3: Cache بعد از Eviction

**وضعیت: تکمیل و اعتبارسنجی شد**

محل: `npgb_find`. شاخهٔ `if (evicted)` بعد از پاک‌سازی contributionهای Flow حذف‌شده، `npgb_recompute_rx_lead_error_locked` و `npgb_recompute_deadline_caches_locked` را اجرا می‌کند. این بازسازی فقط هنگام Eviction اجرا می‌شود؛ مسیر عادی Packet اضافه‌کاری ندارد.

تست Production-linked:
- ۱۶ Flow با Hash یکسان، پنجرهٔ Probe را پر می‌کنند.
- Flow دارای Deadline خارج از پنجره باقی می‌ماند و Flow کم‌استفاده Evict می‌شود.
- Cacheهای TX، RX و کمینهٔ کلی باید Deadline Flow باقی‌مانده را حفظ کنند؛ Slot و Key باقی‌مانده نیز بررسی می‌شوند.
- تست در GCC و MSVC سبز شد. CI: Logic 3 و Pattern Memory در HEAD `21449e8` موفق بودند.

## T4: آموزش Memory از کل Stream

**وضعیت: پیاده‌سازی و تست‌ها تکمیل؛ همراه T5 اعتبارسنجی شد**

مشکل قبلی: هر Burst فقط از Packet اول آموزش می‌دید؛ Stream پیوسته یک Burst بود و برای رسیدن به `min_bursts` معمولاً Eligible نمی‌شد.

تغییر اجراشده در `tools/gbmem_format.py`:
- برای هر Start در Burst، تا `MAX_DEPTH` Gap بعدی به‌عنوان Contextهای مستقل ثبت می‌شود؛ بنابراین Packetهای بعد از هشتم نیز در آمار هستند.
- شناسهٔ Block هر مشاهده برابر `(burst_id, (rows[i].timestamp_us - rows[0].timestamp_us) // 10_000_000)` است. `Node.bursts` اکنون یک Count عددی از Blockهای ۱۰ثانیه‌ای است؛ شناسه‌های ساختگی برای DBهای Loadشده ساخته نمی‌شود.
- Builder دو Pass دارد: Pass اول تمام Contextها را در SQLite موقت شمارش می‌کند؛ سپس Top-K هر جهت انتخاب می‌شود؛ Pass دوم Histogram و شمارش Block/Session فقط برای Nodeهای منتخب را کامل می‌کند. این کار Build کامل قبل از Prune را حفظ می‌کند، بدون نگه‌داشتن میلیون‌ها آبجکت Node در RAM.
- سقف 4096 Node برای هر جهت با ترتیب `sample_count DESC, depth ASC` اعمال می‌شود؛ در تساوی، Node کم‌عمق‌تر نگه داشته می‌شود. Parent closure قبل از Materialize بررسی می‌شود و بعد از Prune نیز هیچ Node یتیمی باقی نمی‌ماند.
- `merge_databases` نیز ابتدا Trie ادغام‌شده را کامل می‌سازد و سپس با همان قانون Prune می‌کند.
- مقدار `gap_split_us` همان مقدار ورودی/تنظیم موجود است؛ مقدار ثابت جدیدی برای تقسیم Burst اضافه نشده است.
- گزارش Rebuild، تعداد کل Blockهای ورودی را فقط وقتی دقیقاً در دسترس است گزارش می‌کند؛ در Merge، به‌جای حدس‌زدن عدد جهانی، `bursts` برابر null و `max_node_blocks` و `node_block_support` جدا ثبت می‌شوند.

تست‌ها:
- Stream پیوستهٔ ۶۰ثانیه‌ای با الگوی `[7800,7800,16000]`: Node واجد شرایط ایجاد شد؛ ۶ Block مستقل شمرده شد؛ جمع Sampleها با فرمول تمام Startها برابر شد.
- Stream با ۶۰۰۰ Packet و Contextهای پرتنوع: سقف 4096 رعایت شد، تمام Sampleهای Root ثبت شدند و همهٔ Nodeهای خروجی از Root قابل‌دسترسی بودند.
- تست Prune با دو جهت و Sample مساوی: Node عمیق‌تر در Tie حذف شد؛ هر دو Trie بدون Orphan باقی ماندند.
- تست‌های Incremental Merge، Replay و C Runtime نیز با semantics جدید تطبیق داده شدند.

**قید مهاجرت که با T5 بسته شد:** فایل‌های v4/v5 با `BurstCount` قدیمی بدون ساخت شناسهٔ Block جعلی خوانده می‌شوند؛ شمارش قدیمی در Merge به‌عنوان حد پایین محافظه‌کارانه حفظ می‌شود. قبل از اولین انتشار v6، فایل قبلی به `.v5.bak` کپی می‌شود. T4/T5 در validation branch با هم تست شده‌اند؛ انتشار Gateway همچنان نیازمند T6 و اجرای Verify محلی Windows است.

## T5: GBPM v6 با Suffix Link و بدون خاموشی دائمی

**وضعیت: تکمیل و اعتبارسنجی شد در `validation/gamebubble-anchor-tick-only`**

- Python و C هر دو GBPM v6 را می‌نویسند/می‌خوانند؛ Node v6 سه فیلد `SuffixLink`, `Mode2Us`, `Mode2Permille` دارد. فعلاً دو فیلد Mode2 صفر می‌مانند؛ محاسبهٔ قلهٔ دوم متعلق به T6 است و هیچ مقدار حدسی درج نشده است.
- Builder بعد از انتخاب و Prune، SuffixLink را از Context واقعی می‌سازد؛ عمق مقصد کمتر است. Loader v4/v5 را با SuffixLink و Mode2 صفر Map می‌کند و v6 را با کنترل NodeBytes، محدوده و عدم چرخه می‌خواند.
- Trainer قبل از جایگزینی Atomic فایل نهایی، نسخهٔ قبلی را به `.v5.bak` کپی می‌کند؛ Backup موجود را بازنویسی نمی‌کند. شمارش Burst قدیمی در v4/v5 بدون ساخت شناسهٔ جعلی حفظ می‌شود و در Merge فقط حد پایین محافظه‌کارانه است.
- Runtime در صورت نبود Child، SuffixLinkها را تا عمق مجاز دنبال می‌کند و سپس Root همان Size را امتحان می‌کند. CurrentNode برای Node غیر Eligible هم حفظ می‌شود؛ Prediction قدیمی قبل از ارزیابی Node جدید پاک می‌شود تا Deadline منقضی/قدیمی دوباره منتشر نشود.
- پس از دو Miss، `CooldownPackets=32` فعال می‌شود؛ Packet محرک و ۳۲ Packet بعدی پیش‌بینی Memory منتشر نمی‌کنند، اما Context همچنان دنبال می‌شود. Cooldown با Burst جدید پاک نمی‌شود؛ با Generation جدید Database Reset می‌شود.
- تست‌ها: v4/v5 Loader در Python و C؛ Backup دقیق قبل از v6 Atomic Publish؛ Suffix fallback برای Context میانی دیده‌نشده در Python و C؛ بازگشت پس از ۳۲ Packet؛ برابری Bucketهای C/Python در تمام مرزهای Gap و Size؛ Windows golden و MSVC.
- CI در HEAD `2f41c49`: Pattern Memory Python، Windows Golden، Windows Inventory Gate، Logic 3 MSVC، Logic 3 GCC، Local-layout include/staging و DNS bridge همگی موفق. Build کامل DLL روی Layout محلی کاربر همچنان `LOCAL-VERIFY` است.

Node جدید (همان فیلدهای فعلی + سه فیلد آخر):

```c
UINT32 Child[GBM_CHILD_BUCKETS];
UINT32 P10Us, P50Us, P90Us, BurstCount, SessionCount, SampleCount, Flags;
UINT32 SuffixLink;      /* 0 = ندارد */
UINT32 Mode2Us;         /* 0 = تک‌قله */
UINT32 Mode2Permille;
```

Builder: `SuffixLink(node)` = Node مسیر همان Context بدون عنصر اول (Root با Size عنصر دوم). عمق آن همیشه کمتر است.

Runtime در `WdnpGbMemoryObserve`:

```c
node = 0; cur = f->CurrentNode;
for (i = 0; cur && i < WDNP_GBM_MAX_DEPTH && !node; i++) {
    node = child_with_neighbor_gap_bucket(cur, gap, size);
    if (!node) cur = m->Nodes[cur].SuffixLink;
}
if (!node) node = m->Roots[root_index(direction, protocol, size)];
f->CurrentNode = node;
```

- `CurrentNode` حتی وقتی Node واجد شرایط نیست باید حفظ شود. کم‌بودن داده فقط جلوی **انتشار پیش‌بینی** را می‌گیرد (همان `GBM_FLAG_ELIGIBLE` فعلی)، نه دنبال کردن Context.
- شرط `PacketIndex == 0` همچنان فقط برای شروع Burst.
- `DisabledUntilBurstEnd` (بعد از دو Miss) به `CooldownPackets = 32` تبدیل شود.
- Loader: `GBM_VERSION 6`، خواندن v4/v5 با `SuffixLink=0`؛ `NodeBytes` بررسی شود؛ `SuffixLink <= NodeCount` و بدون چرخه.
- فایل قدیمی قبل از اولین نوشتن v6 به `.v5.bak` کپی شود.
- `gbm_gap_size_bucket` در C و `gap_bucket/size_bucket` در Python باید تست برابری روی همه مرزها داشته باشند.

تست: Context دیده‌نشده در وسط Stream؛ پیش‌بینی باید حداکثر بعد از دو Packet برگردد.

## CI پس از اتصال Config decay — HEAD `7b7f097d35eab131e38247c7b9784b4e33138546`

- Workflow Pattern Memory: هر سه Job سبز — Windows inventory gate، Python Pattern Memory tests و Windows Golden/C Runtime.
- Windows Golden شامل Production Logic 0/1/2/3 bit-identical probe، C Runtime/Reload/Concurrency و Offline GBPM wrapper/invalid-trace filtering است؛ همه Pass شدند.
- Workflow Logic 3: Portable Logic 3 math tests، DNS bridge MSVC و Local-layout include/staging validation سبز هستند. Job «GameBubble regressions (MSVC)» هنوز در حال اجراست؛ تا پایان آن کل Workflow را سبز اعلام نمی‌کنم.
- `PatternMemoryDecayPermille` در Config و Command Line متصل است؛ تست‌های Config range و C Runtime forwarding مقدار 750 را در Command واقعی بررسی می‌کنند. تست CLI مستقل مقدار 500 را اجرا می‌کند.

---
## ثبت اجرای T6 — تکمیل و اعتبارسنجی

**وضعیت: PASS — CI سبز**

کد T6 روی validation branch در commit `7b7f097d35eab131e38247c7b9784b4e33138546` تکمیل شد. دو Workflow مربوط به این commit سبز هستند:

- Pattern Memory run `51806627831`: هر سه Job سبز؛ Windows inventory gate، Python Pattern Memory tests و Windows Golden/C Runtime. Python suite در هر دو اجرای Windows تعداد ۵۴ تست را اجرا کرد.
- Logic 3 run `51806627843`: هر چهار Job سبز؛ Portable Logic 3 math، GameBubble regressions (MSVC)، DNS cache bridge compile و Local-layout include/staging validation.
- Production Logic 0/1/2/3 bit-identical golden probe در Windows Golden سبز شد.
- Build کامل DLL روی چیدمان محلی `D:\fix\14\6 data base\dll\windivert.vcxproj` از Snapshot گیت‌هاب قابل اثبات نیست و همچنان `LOCAL-VERIFY` است.

### تغییرات اجراشده

- دوخوشه‌ای: `_distribution_summary` روی `log(gap)` با Weighted SSE، حداقل سهم ۲۵٪ برای هر خوشه و فاصلهٔ مرکز هندسی بیش از ۳۰٪. Quantileهای خوشهٔ بزرگ‌تر در P10/P50/P90 و مرکز/سهم خوشهٔ دوم در Mode2Us/Mode2Permille ذخیره می‌شود؛ Stability هر دو خوشه باید برقرار باشد. در تساوی سهم، انتخاب Primary قطعی و به نفع خوشهٔ gap پایین‌تر است.
- Decay: Histogram، Block support و Session support قدیمی Nodeها با `PatternMemoryDecayPermille` Scale می‌شوند و Bin/Nodeهای صفر حذف می‌شوند. Clamp محافظه‌کارانه تضمین می‌کند `sessions <= bursts <= sample_count` پس از rounding مستقل برقرار بماند. `training_session_count` و Trace hashes cumulative می‌مانند، چون شمارندهٔ هویت/تعداد Traceهای یکتا هستند، نه support آماری.
- Drop gate: هم `gbmem_rebuild.py` و هم `build_database` Session دارای Footer معتبر با Drop rate بیشتر از ۱٪ را رد می‌کنند. نرخ از `dropped / (complete + dropped)` محاسبه می‌شود؛ ۱٪ دقیق پذیرفته می‌شود. نام Session و دلیل عددی رد در status و `.recovered.json` ثبت می‌شود؛ در صورت درخواست Trace به Quarantine می‌رود.
- Idempotence: SHA256 هر Trace مصرف‌شده حفظ می‌شود؛ Trace تکراری دوباره Merge نمی‌شود. تست پنج Retry با نام‌های متفاوت ولی بایت یکسان، برابری کامل فایل، Node count و file size را بررسی می‌کند. Packetهای تکراری داخل یک Session حذف نمی‌شوند.
- `PatternMemoryDecayPermille`: در Config struct، Default=900، INI Load، Validator با بازهٔ `0..1000` و فایل‌های `PacketConfig/np_config.ini`، `np_config.ini` و `np_config I Using This Confige.ini` اضافه شده است. مقدار از Config به `WdnpGbMemoryStart` و Command Line ویندوز (`--decay-permille`) می‌رسد. تست C انتقال مقدار 750 و تست Python مقدار 500 را بررسی می‌کند؛ مقدار 0 مجاز است.
- خروجی Builder اکنون در status قابل مشاهده است: Handle stdout/stderr به Child Process ارث داده می‌شود و Command واقعی برای عیب‌یابی ثبت می‌شود.
- Fixtureهای Prefix/Suffix و C Runtime با semantics دوخوشه‌ای جدید تطبیق داده شدند؛ هیچ Assertion، Eligibility gate یا Loader check برای سبز شدن حذف/شل نشده است.

### علت و اصلاح Regressionهای حین کار

- Decay مستقل هر Histogram bin با Floor می‌توانست مجموع Sampleهای باقی‌مانده را کمتر از Block/Session support کند؛ Loader به‌درستی DB ناسازگار را رد می‌کرد. Supportها اکنون به Sample و یکدیگر Clamp می‌شوند، بدون ساختن Sample یا Eligibility جعلی.
- `training_session_count` به‌صورت cumulative حفظ می‌شود تا با تعداد Traceهای یکتا و `processed_trace_hashes` سازگار بماند؛ فقط آمار Node decay می‌شود.
- Handle خروجی Builder ابتدا قابل‌ارث نبود و متن خطای Python به status نمی‌رسید؛ این مسیر اصلاح و خطای واقعی آشکار شد.
- C Runtime Fixtureهای Root غیر Eligible با نسبت نمونه‌ای زیر ۲۵٪ برای خوشهٔ اقلیت ساخته شدند تا تست همان رفتار موردنظرش را بدون تضعیف Runtime بررسی کند.

**نتیجه:** T6 بسته شد. T2 همچنان BLOCKED و Build کامل DLL روی چیدمان محلی همچنان `LOCAL-VERIFY` است؛ این دو وضعیت با PASS شدن T6 تغییر نمی‌کنند.
---

- دو قله: اگر دو خوشه Histogram لگاریتمی هرکدام ≥25% نمونه و فاصله مرکزها >30% بود: `P50/P10/P90` از خوشه بزرگ‌تر، `Mode2*` از دومی. Stability داخل هر خوشه سنجیده شود.
- فراموشی: هنگام Merge شمارش‌های قدیمی در `PatternMemoryDecayPermille` (پیش‌فرض 900) ضرب و صفرها حذف شوند.
- Session با Drop بیش از 1% آموزش داده نشود و دلیلش در status بیاید.
- نمونه تکراری داخل بازی حذف نشود.

تست: Merge پنج‌باره داده یکسان، تعداد Node و حجم فایل ثابت بماند.

## T7: Golden جدید

**وضعیت: تکمیل‌شده؛ Windows CI سبز**

- Baseline ثابت T6: `7b7f097d35eab131e38247c7b9784b4e33138546`.
- Probe جدید: `tests/gamebubble_all_logic_golden_probe.c`. Pattern Memory IN/OUT صریحاً Off است. Logic 2 از `TxL2AB/RxL2AB` خودش استفاده می‌کند؛ Telemetry آن با Logic 1/3 اشتباه گرفته یا صفرسازی نمی‌شود.
- برای جلوگیری از ناقص بودن مقایسه، علاوه بر Forecast bits، NextArrival، EligibleDeadline، Confidence و A/B Telemetry، تمام بایت‌های `WDNP_GB_FLOW` به‌صورت Hex در هر Packet خروجی داده می‌شود؛ بنابراین Stateهای پیش‌بینی و padding/فیلدهای جدید نیز در Golden مقایسه می‌شوند.
- Script: `tests/run_gamebubble_all_logic_golden.ps1`. Baseline T6 و HEAD را در دو Worktree جدا Build می‌کند و تمام سطرها را بدون استثنای Idle-gap مقایسه می‌کند: Logic 0/1/2/3، TX/RX، چهار Trace و همه Packetها.
- Step جدید به Workflow ویندوز `.github/workflows/gamebubble-pattern-memory.yml` اضافه شده است. اجرای اول باید خطاهای احتمالی Probe/Build را رفع کند؛ تا CI سبز نشود T7 بسته نیست.
- Workflow Pattern Memory run `51807737291` سبز شد: inventory gate، هر دو Golden (قدیمی و جدید)، ۵۴ تست Python روی Windows و Offline GBPM wrapper/invalid-trace filtering همگی Pass شدند. Workflow Logic 3 run `51807737286` نیز سبز است.
- در T7 هیچ تغییر Production در Predictor انجام نشد؛ این تسک فقط Probe/Golden/CI را اضافه می‌کند. خروجی Hex تمام بایت‌های `WDNP_GB_FLOW` باعث می‌شود Stateهای پیش‌بینی نیز bit-by-bit مقایسه شوند، نه فقط چند ستون انتخابی.

## T8: زیرساخت کلیدها

**وضعیت: تکمیل‌شده در validation branch؛ CI سبز.**

- \`Tech<Name>InboundMode\` و \`Tech<Name>OutboundMode\` برای N1 تا N6 در struct، default، INI Load و Validator ثبت شدند. همهٔ ۱۲ کلید پیش‌فرض ۰ دارند؛ مقدارهای ۰/۱/۲ پذیرفته و ۳ رد می‌شود.
- INIهای \`PacketConfig/np_config.ini\`، \`np_config.ini\` و \`np_config I Using  This Confige.ini\` هر ۱۲ کلید را با مقدار ۰ و توضیح Shadow/Active دارند.
- Disable Mask به بیت‌های ۰..۲۸ گسترش یافت؛ بیت‌های تازه: ۲۲=Kalman، ۲۳=Conformal، ۲۴=Hazard، ۲۵=BOCPD، ۲۶=Fixed-Share، ۲۷=Conditional، ۲۸=Memory Expert. مقدارهای بیرون از این محدوده در Validator رد می‌شوند.
- این تسک فقط زیرساخت تنظیمات است: هنوز هیچ Expert اجرا یا امتیازدهی نمی‌شود؛ بیت‌های تازه هنوز در مسیر پیش‌بینی مصرف نمی‌شوند؛ همهٔ Modeها Off هستند. هیچ فرمول Predictor، State پیش‌بینی یا مسیر Packet تغییر نکرده است.
- تست‌ها: C Validator برای هر ۱۲ کلید مقادیر ۰/۱/۲ را قبول و ۳ را رد می‌کند؛ Mask کامل \`536870911\` قبول و بیت ۲۹ رد می‌شود. Portable Logic 3 و C Config tests، MSVC strict-config compile، Logic 2 isolation، Golden چهار Logic و Pattern Memory Windows/Python همگی PASS در Workflowهای \`51808567796\` و \`51808567950\`.

فایل جدید `include/np/windivert_np_gamebubble_tech.h`: توابع Pure و State هر تکنیک، جدا برای IN/OUT، داخل Flow. در Eviction و Reset جهت پاک شود.

قرارداد هر Expert: `publish()` قبل از Packet بعدی Forecast ثبت می‌کند؛ `score(actual)` هنگام رسیدن؛ سپس `update(actual)`. نمونه `idle_gap` امتیاز نمی‌گیرد.

## T9: N1 (IMM Kalman) و N6 (Conditional)

**وضعیت: تکمیل‌شده در validation branch؛ CI سبز.**

- فایل `include/np/windivert_np_gamebubble_tech.h` اضافه شد؛ توابع Pure و Stateهای مستقل IN/OUT داخل `WDNP_GB_FLOW.Tech` قرار دارند.
- **N1:** سه مدل IMM با انتقال ۰.۹۵ برای ماندن و ۰.۰۲۵ برای هر جابه‌جایی؛ Constant با `Qlevel=0.01R` و Trend صفر، Trend با `Qtrend=0.001R`، Noisy با `Qlevel=R`. واریانس اندازه‌گیری `R` از مربع Innovation با alpha=۰.۰۵ و کف ۱۰۰۰۰µs² به‌روز می‌شود. Mixing، Predict، Update، Gaussian likelihood و وزن‌دهی Forecast پیاده‌سازی شدند؛ در underflow کامل، وزن‌ها یکنواخت می‌شوند.
- **N6:** جدول ۱۶×۵ با alpha=۰.۱۵ و حداقل ۸ نمونه برای انتشار Forecast. Bucket اندازه از همان نگاشت موجود GBPM یعنی `floor(log2(packet_size))` با سقف ۱۵ استفاده می‌کند؛ Bucket موقعیت ۱، ۲، ۳–۴، ۵–۸ و ۹+ است. T11 موقعیت Burst را در State همان جهت به‌روز می‌کند و `pkt_len` و موقعیت ۱-based را هنگام Publish می‌دهد.
- قرارداد `publish → score(actual) → update(actual)` رعایت شده است. Idle-gap نه امتیاز می‌گیرد و نه State آماری را به‌روز می‌کند؛ ورودی صفر رد و خروجی/نمونهٔ بزرگ به Min/Max کانفیگ محدود می‌شود.
- Reset هر جهت از `npgb_l3_reset` و Reset اختصاصی Logic 2 پاک‌سازی می‌شود؛ Eviction نیز کل Flow را صفر می‌کند.
- Golden چهار Logic برای حفظ بیت‌به‌بیت Prefix قدیمی Flow به‌روزرسانی شد و جداگانه صفر بودن State جدید در حالت Off را بررسی می‌کند. تست GCC/MSVC برای Constant، Trend، Cadence shift، zero/large input، warm-up، استقلال Cellها، idle-gap و Reset سبز است.
- State اصلی N1/N6 حدود ۲.۳ KiB برای هر Flow بود. T11 برای مقایسهٔ paired چهار حلقهٔ ۶۴تایی Float نیز اضافه کرد؛ هزینهٔ حلقه‌های مقایسه حدود ۲ KiB برای هر Flow (حدود ۱ MiB برای ۵۱۲ Slot) است.
- CI: Logic 3 `51810452213` و Pattern Memory `51810452191` هر دو `success`؛ Windows Golden، N1/N6 GCC/MSVC، Logic 2 isolation و MSVC syntax-check پاس شدند. Build کامل DLL به‌علت Inventory محلی ناقص همچنان `LOCAL-VERIFY` است.

## T10: N2 (Conformal) و N3 (Hazard) — فقط Window و زمان Spin

**N2:** حلقه ۶۴ تایی `|actual-pred|`. `err = |actual-pred| > w`. `a += 0.01*(0.10 - err)`، محدود به [0.01,0.50]. `w = quantile(1-a)`، محدود به Min و Jitter Ceiling همان جهت. حداقل ۱۶ نمونه. محل اعمال: بعد از محاسبه `window` در دو تابع Schedule.
**N3 (طبق تصمیم صریح کاربر):** حلقهٔ ۶۴ تایی interval و حداقل ۳۲ نمونه. سقف Lead فعلی حفظ شود؛ N3 زمان شروع Spin را تغییر نمی‌دهد و هرگز Spin را زودتر آغاز نمی‌کند. فقط پایان Spin کوتاه می‌شود: `end = max(deadline, min(current_end, LastArrival + q90))`. `q10` فقط در گزارش Shadow ثبت می‌شود و در محاسبهٔ Start/End یا Deadline مصرف نمی‌شود. `EligibleDeadline` و پیش‌بینی پایه تغییر نمی‌کنند. در حالت Off/Shadow رفتار زمان‌بندی دقیقاً رفتار فعلی می‌ماند؛ فقط گزارش Shadow مجاز است.

مرتب‌سازی فقط آرایه ۶۴ تایی روی Stack.

### قرارداد تکمیلی N3 — جایگزین توقف قبلی

- شروع Spin دقیقاً از مسیر فعلی `deadline - EffectiveLead` می‌آید و N3 حق تغییر آن یا جلو بردن آن را ندارد.
- q10 فقط برای گزارش Shadow ثبت می‌شود؛ در زمان‌بندی Start یا End مصرف نمی‌شود.
- در Mode=Active، فقط End کوتاه می‌شود: `end = max(deadline, min(current_end, LastArrival + q90))`.
- این Clamp تضمین می‌کند End از Deadline زودتر نشود و از End فعلی (Deadline + MissTimeout) دیرتر هم نرود.
- Bounds باید متعلق به همان Flow صاحب کمینهٔ Deadline در همان جهت باشند؛ دادهٔ یک Flow دیگر نباید به Spin آن جهت نشت کند.
- Reset/eviction باید State N3 همان Flow/جهت را پاک کند. خاموش‌کردن N3 باید فقط مصرف آن را متوقف کند و به هیچ Predictor، Memory یا Spin Lead موجود دست نزند.
- این قرارداد رفتار N3 را مشخص می‌کند، اما تا اضافه‌شدن State، اتصال Cache و تست‌های Portable، T10 تکمیل محسوب نمی‌شود.

## T11: N4 (BOCPD) و N5 (Fixed-Share) و Memory در Logic 2

**وضعیت: تکمیل‌شده در validation branch؛ Logic 3 و Pattern Memory CI هر دو PASS.**

**N4:** Run length حداکثر ۳۲، مدل گاوسی، `hazard=1/100`. تغییر وقتی `P(run<=2) > 0.5`. در Active فقط همان مسیر Change-Point موجود را Trigger کند، مسیر Reset تازه نساز.
**N5:** اول Mixture فعلی L3 (`npgb_l3_score/predict`) و Union در L2 را بخوان؛ اگر Fixed-Share موجود است، این تسک را فقط گزارش کن. وگرنه: `loss=min(|e|/pred,1)`، `w*=exp(-0.5*loss)`، Normalize، `w=0.98w+0.02/K`.
**Memory Expert (L2):** `PredictedIntervalUs` حافظه یک Candidate در `npgb_l2_union_predict` با امتیاز Walk-forward خودش. بقیه State را ننویسد.

اتصال هر Logic:

| Logic | Active مجاز |
|---|---|
| 0 | Memory، N2، N3 |
| 1 | موارد 0 + N1، N6 |
| 2 | همه: N1 تا N6 و Memory؛ همه محاسبه و امتیازدهی شوند، وزن بر اساس خطا |
| 3 | Memory، N1، N2، N3، N4، N6 (N1/N6 به‌عنوان Expert؛ Gateهای فعلی دور زده نشوند) |

در Logic 0/1/3 خروجی N1/N6 فقط وقتی جای `p` بنشیند که EWMA خطای آن در ۶۴ نمونهٔ paired حداقل 5% کمتر از `p` فعلی باشد؛ برگشت وقتی دیگر بهتر نیست.

**اتصال Production و تست‌ها:**
- مسیر Logic 1/3 در هر دو جهت، N1 و N6 را پس از Observe/Update قبلی Publish می‌کند. State و امتیاز هر جهت مستقل است؛ Shadow فقط آموزش/امتیازدهی می‌کند و خروجی را عوض نمی‌کند.
- معیار انتخاب برای هر Expert، EWMA خطای خودش در برابر EWMA خطای پایه روی دقیقاً همان Packetهاست. اگر Candidate در ۶۴ نمونهٔ paired حداقل ۵٪ بهتر نباشد، `p` پایه حفظ می‌شود؛ اگر دیگر بهتر نباشد، انتخاب خودکار به پایه برمی‌گردد.
- Logic 3 فقط وقتی اجازهٔ انتخاب N1/N6 می‌دهد که Gate موجود L3 قبلاً Blend را از Incumbent جدا کرده باشد؛ N1/N6 نمی‌توانند `TxL3UsingIncumbent/RxL3UsingIncumbent` را دور بزنند.
- در Logic 2، N1 و N6 دو Candidate مستقل در Slotهای 20 و 21 هستند؛ Memory همچنان Slot 19 است. Union و Fixed-Share به ۲۲ Candidate گسترش یافتند؛ امتیاز N1/N6 از State مستقل Walk-forward می‌آید و Candidateهای Shadow وارد خروجی نمی‌شوند.
- Off هر دو Expert، State مقایسه را صفر نگه می‌دارد تا Golden چهار Logic در حالت Off بایت‌به‌بایت سالم بماند. Reset جهتی، فقط حلقه‌ها و Expert همان جهت را پاک می‌کند.
- تست‌ها: `test_expert_compare_64_sample_gate` (۶۴ نمونه، Shadow، Active، برگشت و idle-gap)، `test_l2_union_n1_n6_candidate_slots`، Fixed-Share Slotهای 19/20/21 و `check_gamebubble_n1_n6_wiring.py`. Guard جداسازی Logic 2 فقط همین Hookهای مشخص را نرمال می‌کند؛ سایر بخش‌های مسیر Post/Pre همچنان byte-identical محافظت می‌شوند.
- CI روی HEAD `32de3bc296b0c069d1cb3e45b71dfd0ab8bcf59d`: Logic 3 run `51830116811` و Pattern Memory run `51830116839` هر دو success؛ Portable GCC، N1/N6 GCC/MSVC، MSVC syntax-check همهٔ سورس‌های staged، Logic 2 isolation، Golden چهار Logic و Pattern Memory Python PASS. Full DLL build به‌علت Inventory محلی خارج از Snapshot Skip شد و PASS محسوب نمی‌شود.

## T12: ترکیب نرم و Drift Guard (هر دو پیش‌فرض Off)

**ترکیب نرم** (`PatternMemoryBlendMode`، فقط Logic 0/1/3): در Active، فقط Deadline ترکیب شود:
`w = clamp((SampleCount - 8) / 24, 0, 1)` و `deadline = base + w * (mem - base)`.
اگر `base == 0` باشد، رفتار `PatternMemoryColdArm` فعلی اعمال شود. State مدل تغییر نکند. در Logic 2 ترکیب نکن؛ وزن Expert همین کار را می‌کند.

**Drift Guard** (`PatternMemoryDriftGuard`): جدا برای هر Flow و جهت، در ۱۶ پیش‌بینی امتیازدهی‌شده خطای Memory را با خطای پیش‌بینی پایه همان Packet مقایسه کن. اگر میانگین خطای Memory بیشتر بود، Memory برای ۲۵۶ Packet در آن Flow فقط Shadow شود و شمارنده‌اش در status بیاید. Node دیتابیس از Runtime تغییر نکند؛ فراموشی فقط کار Trainer است (T6).

تست: الگوی تغییرکرده باید Guard را فعال کند؛ الگوی ثابت نباید.

### اجرای Production و اعتبارسنجی T12 — تکمیل‌شده

- Config در `WDNP_CFG_GAME_BUBBLE` اضافه شد: `PatternMemoryBlendMode` با مقادیر ۰=Off، ۱=Shadow، ۲=Active و `PatternMemoryDriftGuard` با پیش‌فرض FALSE. Validator بازهٔ Blend را به ۰..۲ و Guard را به Boolean محدود می‌کند. هر دو پیش‌فرض خاموش‌اند.
- Soft Blend در `WdnpGbMemoryApplyDeadlineEx` فقط برای Logic 0/1/3 اجرا می‌شود. وزن دقیق از `SampleCount` نود دیتابیس می‌آید: ۸ نمونه یا کمتر وزن صفر، ۲۰ نمونه وزن ۰٫۵ و ۳۲ نمونه یا بیشتر وزن ۱. در حالت Shadow، Deadline ترکیبی فقط در Runtime state نگهداری می‌شود و Deadline پایه تغییر نمی‌کند. اگر Deadline پایه صفر باشد، ColdArm فعلی مرجع می‌ماند. در Logic 2 Soft Blend اعمال نمی‌شود؛ رفتار Expert-weighted موجود حفظ شده است.
- Drift Guard در هر Flow و جهت، خطای `PredictedIntervalUs` حافظه و Forecast پایهٔ همان Packet را با خطای مطلق مقایسه می‌کند. فقط پیش‌بینی‌های معتبر و غیر idle وارد پنجره می‌شوند؛ تغییر Logic selector پنجرهٔ paired را از نو شروع می‌کند تا Forecast دو Logic با هم مقایسه نشوند. اگر مجموع خطای Memory در ۱۶ نمونه از پایه بیشتر باشد، Memory برای ۲۵۶ Packet همان Flow/جهت Shadow می‌شود؛ Packet فعال‌سازی هم جزو همین ۲۵۶ Packet است. اگر Memory بدتر نباشد، Guard فعال نمی‌شود.
- State جدید Drift/Blend داخل جدول Runtime متعلق به `WDNP_GB_MEMORY` و با کلید pointer پایدار هر جهت نگهداری می‌شود؛ هیچ فیلدی به `WDNP_GB_MEMORY_FLOW` یا `WDNP_GB_FLOW` اضافه نشد. Lookup معمول Flow از مسیر atomic fast-path است و فقط تخصیص Slot جدید Lock می‌گیرد. این کار Golden چهار Logic و layout Flow را حفظ می‌کند. در Logic 2، Candidate حافظه همچنان Publish/Score می‌شود؛ هنگام فعال بودن Guard فقط خروجی Candidate از Union و Fixed-Share کنار گذاشته می‌شود، بدون Reset یا تغییر Mode خود Expert.
- Status JSON شمارنده‌های `drift_guard_activations` و `drift_guard_shadowed_packets` را به تفکیک Logic و جهت گزارش می‌کند. هیچ GBPM node، نسخهٔ فایل، Trainer، قانون Forgetting یا فرمول Predictor تغییر نکرده است.
- تست‌ها: `test_pattern_memory_drift_guard` (۱۶ نمونه، فعال‌سازی، شمارش دقیق ۲۵۶ Packet، عدم فعال‌سازی وقتی Memory بهتر است، idle exclusion و خاموش‌کردن Guard)، تست وزن Blend برای ۸/۲۰/۳۲ نمونه، تست Status JSON، تست Config ranges و `check_gamebubble_memory_t12_wiring.py`. `check_gamebubble_logic2_isolation.py` نیز Hook جدید را محدود و صریح بررسی می‌کند.
- CI روی HEAD `c7e59507510c8826af30156523133f21b687bf7e`: Logic 3 run `51832996231` — Portable GCC PASS، MSVC Regression PASS، MSVC syntax-check همهٔ سورس‌های Stage‌شده PASS، DNS bridge compile PASS، Logic 2 isolation PASS. Pattern Memory run `51832956422` — Windows Inventory gate PASS، Pattern Memory Python PASS، Golden چهار Logic PASS.
- Build کامل DLL در CI به‌علت نبود Inventory کامل فایل‌های محلی اجرا نشد؛ این مورد PASS محسوب نمی‌شود و `LOCAL-VERIFY` باقی است. Off/Shadow/Active روی Sessionهای دیده‌نشده و معیارهای نهایی MAE/p95/Hit/False Arm هنوز جزو T13 هستند.

## T13: قبولی و تحویل

برای هر تکنیک × Logic × جهت، روی Sessionهای دیده‌نشده: Off در برابر Shadow (باید یکسان) و Active. شرط Active: MAE و p95 بدتر نشده و حداقل یکی بهتر؛ Hit کمتر و False Arm بیشتر نشده. در غیر این صورت پیش‌فرض Off بماند و عدد گزارش شود. برای L2 زمان پردازش p99 گزارش شود؛ اگر از Lead پیش‌بینی بیشتر است، رفع شود.

### Harness پذیرش T13 — آمادهٔ اجرا، نه قبولی نهایی

- فایل `tools/gamebubble_t13_acceptance.py` خروجی Replay واقعی را می‌خواند و دادهٔ مصنوعی را به‌جای Session واقعی قبول نمی‌کند. Manifest باید `train_traces` و حداقل دو `test_traces` را مشخص کند؛ SHA-256 آموزش و آزمون باید کاملاً جدا باشد.
- ماتریس Predictor در Manifest برای ۹ شناسهٔ `PatternMemory`=[0,1,2,3]، `N1`=[1,2,3]، `N2`=[0,1,2,3]، `N3`=[0,1,2,3]، `N4`=[2,3]، `N5`=[2]، `N6`=[1,2,3]، `MemoryExpert`=[2] و `SoftBlend`=[0,1,3] اجباری است. هر Mode از هر تکنیک باید هم CSV Replay و هم Timing CSV داشته باشد؛ هرکدام می‌تواند یک فایل ترکیبی یا آرایه‌ای از چهار فایل Logic 0..3 باشد و ترتیب Sessionهای GBTR در تمام اجراها باید یکسان باشد. خروجی Production مربوط به `PatternMemory` نیز در همین ماتریس برای Off/Shadow/Active و عدم Regression کنترل می‌شود؛ کیفیت پیش‌بینی حافظه به‌صورت مستقل با گزارش `gbmem_replay.py` و train/test فایل‌های `.bin` و baseline sidecarهای واقعی Production سنجیده می‌شود. هر بسته در sidecar دقیقاً یک ردیف با Logic انتخاب‌شدهٔ همان جهت دارد؛ برای پاس‌شدن Gateهای Aggregate هر ۸ Logic×Direction، Sessionهای held-out باید در مجموع هر چهار Logic را پوشش دهند. Manifest بخش `pattern_memory` را با مسیر traceها، baseline sidecarها و گزارش JSON می‌دهد. مثال Manifest چهار held-out trace (یکی برای هر Logic) را نشان می‌دهد. `DriftGuard` حالت Predictor سه‌مرحله‌ای ندارد و معیار اختصاصی ۱۶/۲۵۶ آن در تست T12 پوشش داده شده است. قالب آمادهٔ Manifest در `tools/gamebubble_t13_manifest.example.json` قرار دارد.
- Harness وجود هر ۸ گروه Logic×Direction را برای هر Session کنترل می‌کند؛ Off و Shadow در Replay و رفتار Spin Poll باید یکسان باشند. در Active، Logicهای غیرمجاز هر تکنیک باید با Off یکسان بمانند و Spin mode/previous_forecast نیز باید با Off برابر باشد تا تکنیک‌ها نتوانند دسترسی Spin Poll را سرکوب کنند. N2 فقط Window را تغییر می‌دهد؛ N3 فقط Spin-End را تغییر می‌دهد و باید Spin active-time/p95 را بدون افت Coverage بهتر کند؛ `PatternMemory` و `SoftBlend` فقط Deadline را تغییر می‌دهند؛ کیفیت خود Memory علاوه بر عدم Regression در Replay با گزارش مستقل GBPM سنجیده می‌شود و SoftBlend با معیار Spin ارزیابی می‌شود. N1/N4/N5/N6/MemoryExpert با MAE/p95/Hit/False-Arm سنجیده می‌شوند. برای همهٔ گروه‌های مجاز، هیچ معیار مرتبطی نباید بدتر شود و حداقل یک معیار مرتبط باید بهتر شود؛ برای PatternMemory بهبود P50/P95 گزارش GBPM معیار بهبود است. گزارش PatternMemory باید هر ۸ aggregate Logic/direction gate را پاس کند؛ `min_samples` گزارش حداقل ۱۰۰ باشد و `paired_samples` هر Aggregate و هر Prefix-node واجد شرایط نیز حداقل به همان مقدار برسد. فقط Prefix-nodeهایی که `node_promotion_eligible=true` دارند باید P50/P95 را بهتر و Miss/False-Arm را مساوی یا کمتر کنند؛ Nodeهای false باید Unpromoted بمانند و اگر هیچ Node واجد شرایطی وجود نداشته باشد، T13 رد می‌شود. Hash تکراری در Train/Test PatternMemory یا baseline sidecarها رد می‌شود. فهرست Sessionها، ترتیب Train، Hash فایل‌های GBTR و Hash هر baseline sidecar باید با Manifest دقیقاً تطابق داشته باشد. در شکست معیار، JSON گزارش همچنان Off/Active numbers، Hashهای GBTR و دلیل شکست را نگه می‌دارد و Exit Code غیرصفر می‌دهد؛ بنابراین هیچ Active ناموفق به‌طور خودکار Promote نمی‌شود.
- تمام Timing CSVها باید ستون‌های `session, flow, dir, logic, process_us, spin_mode, previous_forecast, prearrival_coverage_us` را داشته باشند و با Replay ردیف‌به‌ردیف هم‌هویت باشند. برای L2، p99 زمان پردازش جداگانه برای OUT و IN محاسبه می‌شود و در هر جهت باید از کمترین Lead مثبت پیش‌بینی کمتر باشد؛ این معیار محافظه‌کارانه است و به‌جای میانگین Lead استفاده نمی‌کند.
- پروتکل بستهٔ دادهٔ PatternMemory: Traceهای Train و Test باید Sessionهای جدا و Hashهای متفاوت داشته باشند. برای پوشش کامل هر چهار Logic، مثال Manifest چهار held-out فایل `heldout-logic0.bin` تا `heldout-logic3.bin` و چهار sidecar متناظر `*-baseline.csv` دارد؛ هر sidecar باید نام Session متناظر را در ستون `session_id` داشته باشد، برای هر packet دقیقاً یک ردیف با Logic واقعاً فعال در همان جهت ثبت کند و Footer آن `dropped=0` باشد. مجموع Sessionها باید هر ۸ گروه Logic×Direction را پوشش دهد. سپس گزارش مستقل با این قالب ساخته می‌شود:
  ```powershell
  python tools/gbmem_replay.py --train <train-1.bin> <train-2.bin> --test <heldout-logic0.bin> <heldout-logic1.bin> <heldout-logic2.bin> <heldout-logic3.bin> --baseline-csv <heldout-logic0-baseline.csv> <heldout-logic1-baseline.csv> <heldout-logic2-baseline.csv> <heldout-logic3-baseline.csv> --report <pattern-memory-report.json>
  ```
  این گزارش و همان Trace/sidecarها در بخش `pattern_memory` Manifest ارجاع داده می‌شوند. مقدار `--min-samples` نباید از ۱۰۰ کمتر باشد؛ برای هر Logic×Direction و هر Prefix-node واجد شرایط حداقل ۱۰۰ نمونهٔ جفت‌شده لازم است. CSVهای Predictor جداگانه باید برای هر Mode هر ۸ گروه Logic×Direction را در هر Session داشته باشند.
- اجرا: `python tools/gamebubble_t13_acceptance.py --manifest <manifest.json> --json-out <report.json>`. همین اجرا به‌صورت اختیاری از `tools/run_local_verify.ps1 -T13Manifest <manifest.json>` نیز قابل فراخوانی است.
- تست‌های Harness در `tools/tests/test_gamebubble_t13_acceptance.py` شامل Off/Shadow mismatch، عدم بهبود، Regression در Active، N2 Window-only، N3 Spin-End-only، PatternMemory/SoftBlend Deadline-only، no-op PatternMemory Active، عدم تغییر Spin availability، جلوگیری از اثر Active خارج از Logic مجاز و Spin Poll coverage، ستون‌های اجباری timing، گزارش PatternMemory، تطبیق Hash و ترتیب Session، baseline sidecar hash، Node واجد/فاقد شرایط، min_samples و paired_samples زیر ۱۰۰، duplicate Train/Test GBPM content، اعتبار Schema فایل Manifest نمونه، نقص Logic/جهت، duplicate/overlap GBTR و عبور p99 از Lead است. تست‌های `tools/tests/test_gbmem_replay.py` نیز sidecar per-packet، رد چند Logic برای یک packet، Footer/coverage و SHA-256 baseline را کنترل می‌کنند. روی HEAD `8d577e9` کل Python suite شامل ۸۱ تست با ۳ Skip موفق شد. این تست‌ها فقط Harness و Replay tool را اعتبارسنجی می‌کنند و جایگزین Sessionهای واقعی T13 نیستند.
- هنوز Sessionهای held-out واقعی و CSVهای Off/Shadow/Active برای تمام تکنیک‌ها در Repository موجود نیستند؛ بنابراین T13 همچنان PENDING است و هیچ ادعای قبولی عملکردی ثبت نمی‌شود.

تست‌های نهایی (موارد ویندوزی را کاربر با `tools/run_local_verify.ps1` اجرا می‌کند): همه `tests/` و `tools/tests/`، Build MSVC x64، اجرای واقعی Windows (دو دور آموزش، Kill کردن برنامه، خواندن GBPM قدیمی).

تحویل هر تسک:

```
Task / commit:
Files changed (GitHub path -> dll\... path):
Config keys + defaults:
Tests run + result:
Tests NOT run + reason:
Replay before/after per logic/direction:
Deviations from this document:
```


### ثبت اجرای مجدد بخش ۰.۱ و آزمون‌های مستقل T3/T4 — HEAD `95447517273d75f5fa03f44b650a2aa928a21ff2`

- Workflow Logic 3 `51811057694`: چهار Job سبز؛ Portable suite با GCC برابر `PASS=31 FAIL=0`. این اجرا شامل Replay تولیدی دو Session مصنوعی، self-testهای T1 و Tick Anchor، تست Eviction Cache مربوط T3 و بقیه تست‌های قابل‌حمل بود. Job کامل DLL به‌دلیل Inventory محلی ناقص عمداً Skip شد؛ Build کامل Windows همچنان `LOCAL-VERIFY` است.
- Workflow Pattern Memory `51811057711`: هر سه Job سبز؛ `windows-inventory-gate`، Windows Golden چهار Logic، Python Pattern Memory و Trace/Trie tests.
- T3 و T4 مستقل از T2 هستند و روی همین HEAD، با این CI سبز بسته‌اند؛ هیچ تغییر Predictor برای سبز شدن آن‌ها انجام نشد.
- در نسخهٔ فعلی `GameBubble-WorkOrderg.md` فقط بخش `۰.۱` وجود دارد و بخش مستقلی با عنوان `۰.۲` پیدا نشد. بنابراین ۰.۱ با CI اجرا/تأیید شد؛ ۰.۲ را حدس نزدم یا با محتوای دیگری جایگزین نکردم.

### معیار ثبت T2 و محدودیت سنجش Spin

- معیار عدم‌بدترشدن موجود در `tests/gamebubble_logic3_replay_test.c`: `L3 MAE <= L1 MAE * 1.001`، به‌علاوه `Coverage >= L1 - 0.5pp`، `Early <= L1 + 0.2pp` و `Late <= L1 + 0.2pp`. اگر Alternate منتشر نشده باشد، برابری دقیق معیارها نیز مطالبه می‌شود.
- در noisy، MAE از `1485.56` به `1487.44µs` رفت؛ سقف مجاز `1487.04556µs` بود، پس به‌اندازهٔ `0.39444µs` از سقف عبور کرد. Coverage از `65.00%` به `65.88%` و Early از `33.72%` به `32.84%` رفت؛ Late هر دو `0.00%` بود. بنابراین رد T2 بر اساس MAE بوده، نه اینکه Coverage/Early در این سناریو بدتر شده باشند.
- Shift مربوط به sigma یک Lead عمدی است؛ بنابراین خطای `|eligible-actual|` به‌تنهایی معیار کافی نیست و حتی ممکن است Lead مفید را به‌اشتباه خطا حساب کند. علاوه بر MAE/Coverage/Early/Late/False-arm و bit-exact بودن `NextArrivalUs` و `EnsemblePredIntervalUs`، باید پوشش Spin پیش از Arrival و مدت فعال بودن تصمیم Spin Poll نیز سنجیده شود.
- معیارهای Spin Poll در Replay تولیدی با `WdnpGameBubbleGetSpinPollDecisionEx`، ساعت مجازی و resolution برابر 100µs اندازه‌گیری می‌شوند. `prearrival_coverage_pct`، مجموع `spin_poll_active_us_forecast` و p95 هر interval، OUT/IN و جداگانه برای Logic 1/3 ثبت می‌شوند. این مقدار مدت فعال بودن تصمیم Poll در interval هر Flow است، نه CPU busy-time یک Thread واقعی؛ Replay عمداً هیچ Spin worker راه‌اندازی نمی‌کند. هیچ آستانهٔ جدیدی برای Spin اختراع نشده و تا رفع Regression سناریوی noisy، T2 BLOCKED می‌ماند.


### T10 — مرحلهٔ اول N3: State و Quantile core (بدون تغییر زمان‌بندی)

- State مستقل TX/RX برای N3 به `WDNP_GB_TECH_FLOW_STATE` افزوده شد: ring ثابت ۶۴ interval، حداقل ۳۲ نمونه، Q10 و Q90 با nearest-rank quantile و timestamp آخرین نمونه.
- q10 صرفاً diagnostic است؛ هیچ مسیر Start/End/Deadline آن را مصرف نمی‌کند. q90 فعلاً فقط محاسبه و نگهداری می‌شود؛ هنوز به Spin-End cache متصل نشده است.
- idle gapها وارد ring نمی‌شوند تا وقفهٔ طولانی بازی q90 را به‌طور مصنوعی بالا نبرد. Timestamp تکراری duplicate ایجاد نمی‌کند؛ rollback تاریخچهٔ N3 همان جهت را reset می‌کند.
- Reset جهت TX/RX، State N3 همان جهت را نیز پاک می‌کند و State جهت مقابل دست‌نخورده می‌ماند.
- تست جدید در `tests/gamebubble_tech_test.c`: warm-up مرز ۳۲، q10/q90، duplicate timestamp، idle-gap exclusion، ring rollover تا ۶۴، rollback و reset جهت‌دار. این مرحله هیچ Scheduler یا Spin behavior را تغییر نمی‌دهد.
- جمع‌آوری آنلاین State، گزارش q10 فقط در Shadow، اتصال q90 به Spin-End cache صاحب کمینهٔ Deadline و تست Production Spin Poll اکنون تکمیل شده‌اند. N2 نیز در مسیر Capture/Schedule هر چهار Logic و دو جهت پیاده‌سازی و آزموده شده است.


### T10 — مرحلهٔ دوم N3: جمع‌آوری آنلاین و Spin-End مستقل

- N3 در wrapper مستقل Capture، پس از بررسی timestamp و پیش از اجرای Packet/Scheduler، از فاصلهٔ واقعی بین دو Capture همان Flow تغذیه می‌شود؛ بنابراین تمام Selectorها از یک منبع زمان‌بندی‌شده و بدون دست‌کاری توابع Packet مشترک استفاده می‌کنند. این مسیر نیز قبل از Predictor تحت Lock اجرا می‌شود. Mode=Off فقط State خود N3 را پاک/متوقف می‌کند؛ تغییر Mode بین Off/Shadow/Active تاریخچهٔ N3 را reset می‌کند تا نمونه‌های قدیمی با تنظیم جدید مخلوط نشوند.
- q10 فقط در Mode=Shadow در Status JSON به‌صورت میانگین Flowهای آموزش‌دیده گزارش می‌شود. q90 فقط در Mode=Active مصرف می‌شود.
- Cacheهای TX/RX اکنون owner Flow جدا دارند؛ Spin-End از q90 همان Flow صاحب کمینهٔ Deadline محاسبه می‌شود. Eviction و Recompute، Deadline، Owner و Spin-End را با هم تازه‌سازی می‌کنند.
- در Spin Poll فقط وقتی Deadline رسیده و Mode=Active است، اگر `now > SpinEnd` باشد Spin متوقف می‌شود. شرط شروع فعلی `deadline - EffectiveLead` و تمام محاسبات Lead بدون تغییر مانده‌اند؛ End با فرمول محافظه‌کارانهٔ `max(deadline, min(current_end, LastArrival + q90))` (که `current_end` همان سقف فعلی Deadline + MissTimeout است) محدود است.
- تست Pure برای q90 قبل از Deadline، داخل MissTimeout، بیرون MissTimeout و سرریز UINT64 افزوده شد. تست Production-linked cache/Spin Poll نیز TX/RX، مرز Lead، پایان q90، Off/Shadow، warm-up و tie شدن دو Flow صاحب Deadline را بررسی می‌کند. در آزمون، q90 فقط Spin-End Flow صاحب کمینه را کوتاه کرد و Start/Lead و Deadline ثابت ماندند.


### T10 — مرحلهٔ سوم N3: آزمون Production Spin Poll

- تست Production-linked در `tests/gamebubble_replay_all.c` مستقیماً `WdnpGameBubbleGetSpinPollDecisionEx` را فراخوانی می‌کند.
- اثبات می‌کند قبل از مرز فعلی `deadline - Lead`، N3 شروع را جلو نمی‌برد؛ در مرز Lead شروع دقیقاً مثل قبل است؛ با Active، Spin تا q90 ادامه دارد و پس از End متوقف می‌شود بدون اینکه `deadline_missed` را به‌اشتباه TRUE کند.
- Mode=Shadow و Off، همچنین q90 آموزش‌ندیده، همان پنجرهٔ قدیمی Spin را حفظ می‌کنند. Spin-End کوچک‌تر از Deadline نیز با Clamp دفاعی نمی‌تواند پیش از Deadline پایان دهد.
- CI مرحلهٔ قبلی N3: Portable `PASS=31 FAIL=0`؛ MSVC syntax-check تمام سورس‌های staged موفق؛ Logic 2 isolation و Capture timestamp/reorder tests موفق؛ Windows golden چهار Logic و T6 موفق؛ Pattern Memory Windows tests موفق. Build کامل DLL به‌دلیل ناقص بودن Inventory پروژه در این CI عمداً Skip است و هنوز باید در محیط Windows محلی تأیید شود.


### T10 — N2 Conformal: پیاده‌سازی و تصمیم‌های محافظه‌کارانه

- State مستقل TX/RX در `Tech` اضافه شد: Ring با ظرفیت ۶۴ residual، Warm-up حداقل ۱۶ نمونه، `Alpha=0.10` در اولین Observation معتبر، گام `0.01` و Clamp آلفا به `[0.01, 0.50]`. Reset/Off تمام بایت‌های State را صفر نگه می‌دارد تا Golden چهار Logic حتی در حالت غیرفعال تغییر نکند.
- Residual برابر `abs(actual_interval - previous_predicted_interval)` است. Error indicator با Width قبلی سنجیده می‌شود؛ سپس Alpha به‌روزرسانی و nearest-rank quantile در سطح `1-Alpha` محاسبه می‌شود. این ترتیب برای آنلاین بودن و جلوگیری از امتیازدهی نمونه با Width خودش انتخاب شد.
- Width بین `Outbound/InboundAdaptiveWindowMinUs` و `Outbound/InboundJitterWindowCeilingUs` محدود می‌شود. قبل از ۱۶ نمونه، Window پایه بدون تغییر باقی می‌ماند.
- سند N2 دربارهٔ Idle Gap صریح نبود؛ انتخاب محافظه‌کارانه این شد که فاصله‌ای که از `Outbound/InboundIdleResetMs` همان جهت عبور می‌کند، residual محسوب نشود. وقفهٔ طولانی Forecast cadence قبلی را معتبر نمی‌کند؛ مسیر Reset عادی همچنان مالک lifecycle است. تست Production Capture این رفتار را برای Off/Shadow/Active در چهار Logic و دو جهت بررسی می‌کند.
- برای حفظ Guard جداسازی Logic 2، Scheduler مشترک Logic 0/1/3 تغییر نکرد: Capture wrapper پیش از Packet، Forecast قبلی را امتیازدهی می‌کند؛ بعد از بازگشت Scheduler، فقط `EffectiveWindowUs` را انتخاب می‌کند. Logic 2 همین انتخاب را در Scheduler مستقل خودش انجام می‌دهد؛ هیچ شرط Logic 2 به Scheduler مشترک اضافه نشده است. Mode=Shadow فقط آموزش/گزارش می‌دهد؛ Mode=Off State اختصاصی N2 را صفر نگه می‌دارد؛ Active فقط پس از Warm-up، Width را اعمال می‌کند.
- تغییر Mode، State N2 را پاک می‌کند و interval عبوری از لحظهٔ تغییر را امتیاز نمی‌دهد. این کار از ترکیب دادهٔ Shadow و Active جلوگیری می‌کند.
- آزمون‌های Pure برای Alpha، Quantile، حداقل/سقف Window، Warm-up، Duplicate timestamp، Ring rollover، Rollback، Idle-gap exclusion و انتخاب Window در Off/Shadow/Active اضافه شدند. تست Production Capture/Schedule برای Logic 0/1/2/3 و هر دو جهت ثابت کرد Forecast/Deadline/Confidence در Off/Shadow/Active یکسان می‌مانند؛ Shadow Window را عوض نمی‌کند؛ Active پس از ۱۶ نمونه Width آموزش‌دیده را اعمال می‌کند؛ Idle Gap امتیاز نمی‌گیرد. Portable GCC و MSVC Production replay این مسیر را PASS کردند.


## ثبت اجرای بخش ۰.۱ و وضعیت بخش ۰.۲

- HEAD کد اعتبارسنجی‌شده: `db1b9acbfd5769c7dc12642d5bff7812b74ab13c`؛ Workflowها: Logic 3 `51821744762` = `success` و Pattern Memory `51821744743` = `success`.
- `tests/run_portable.sh`: `PASS=31 FAIL=0`. تست Production N3 cache/Spin Poll، N2 Capture/Schedule چهار Logic و دو جهت، تست eviction cache مربوط T3، replay تولیدی و Python Pattern Memory/Trace همگی PASS شدند؛ T3/T4 مستقل از T2 باقی مانده‌اند.
- تست T2 Spin Poll در Windows CI، پس از اصلاح اندازه‌گیری per-Flow، OUT/IN و Logic 1/3 را با 2502 Forecast interval برای هر جهت گزارش کرد. این تست برای ارزیابی lead/coverage است و به‌تنهایی T2 را از BLOCKED خارج نمی‌کند.
- Windows CI: GameBubble regressions، MSVC expert-state، Logic 2 isolation، capture timestamp/reorder، MSVC syntax-check تمام سورس‌های staged، Local-layout resolver و DNS cache bridge همگی PASS.
- Pattern Memory Windows job: inventory gate، Python suite و Golden چهار Logic/T6 همگی PASS. اولین اجرای قبل از اصلاح reset در N2 روی `tech_state_zero` شکست خورد؛ علت، non-zero بودن State در Reset/Off بود. Reset به byte-zero اصلاح شد و Alpha فقط در اولین Observation معتبر مقداردهی می‌شود؛ Golden مجدد PASS شد.
- Build کامل DLL در CI به‌درستی Skip شد، چون فایل‌های محلی خارج از Snapshot موجود نیستند؛ این مورد PASS محسوب نمی‌شود و در فهرست `LOCAL-VERIFY` باقی می‌ماند.
- ابزار `tools/run_local_verify.ps1` اکنون Build کامل Release|x64، MSVC C regression tests، GameBubble idle/reseed/GBTR replay/Golden، Pattern Memory Python و Static guards را در یک اجرا جمع می‌کند؛ خروجی `local-verify.log` و خط نهایی `RESULT=PASS/FAIL` است. Syntax اسکریپت در Windows CI parse شده؛ خود Runner و Build کامل DLL فقط روی چیدمان محلی کاربر اجراشدنی‌اند و هنوز اجرا نشده‌اند.
- بخش مستقل با عنوان `۰.۲` در این نسخهٔ Work Order وجود ندارد؛ مطابق قرارداد ۰.۱، هیچ معیار یا دستور جایگزینی ساخته نشد.

- اجرای N2 idle-gap guard: در آزمون Production، وقفهٔ بالاتر از IdleReset همان جهت به‌عنوان residual ثبت نشد؛ هر چهار Logic و هر دو جهت PASS شدند. این انتخاب در کد Capture پیش از Observe اعمال می‌شود و به Predictor پایه دست نمی‌زند.

---

### اصلاح اعتبار اندازه‌گیری T2 و جداسازی اثر Sigma — 2026-12-25

**این ثبت، اعداد قدیمی Spin Poll را که در بخش قبلی با عنوان per-Flow آمده‌اند، صریحاً جایگزین می‌کند.** آن اندازه‌گیری زمان Poll سراسری هر جهت را به تمام Flowهای دارای LastArrival نسبت می‌داد؛ در نتیجه یک Poll می‌توانست به‌اشتباه به چند Flow اعتبار داده شود. آن اعداد برای تصمیم‌گیری T2 معتبر نیستند.

- اصلاح فقط در ابزار Replay و فایل tests/gamebubble_replay_all.c انجام شد؛ commit: d4f5c452c6ff98e401fd9d1224d418ffa0400ba5.
- اکنون هر نمونهٔ 100µs فقط به Flowهایی نسبت داده می‌شود که Deadline جهت آن‌ها برابر کمینهٔ سراسری همان جهت است. در حالت Tie، تمام Flowهای هم‌Deadline سهم می‌گیرند. زمان کل Poll جهت نیز جداگانه و فقط یک‌بار شمارش می‌شود.
- هیچ فایل Production یا فرمول Logic 0/1/2/3 در این اصلاح تغییر نکرد.

**Spin Poll صحیح‌شده، دو GBTR Session، هر جهت 2502 Forecast interval:**

| جهت | Logic | Pre-arrival coverage | Active time در Forecast intervalها | p95 هر interval |
|---|---:|---:|---:|---:|
| OUT | L1 | 37.25% | 6,636,800µs | 10,300µs |
| OUT | L3، Sigma روشن | 33.57% | 7,119,400µs | 11,900µs |
| IN | L1 | 34.13% | 7,105,000µs | 10,500µs |
| IN | L3، Sigma روشن | 30.86% | 7,510,000µs | 12,100µs |

زمان کل Poll سراسری، جدا از مجموع Forecast intervalها: L1 برابر OUT/IN=6,673,200/7,140,600µs و L3 برابر 7,156,200/7,545,000µs است. این مقدار CPU busy-time نیست؛ مدت فعال بودن تصمیم Poll در ساعت مجازی Replay است.

**آزمون Ablation برای جداسازی Sigma:**

- در commit 776b73822f725d6d1835409a12311719c3ab0629 گزینهٔ test-only به نام --disable-l3-sigma اضافه شد؛ فقط L3DeadlineSigmaKPermille را برای Replay برابر صفر می‌کند. commit اجرای مقایسه و Assertionها: 8c0723d33591a71fbadf34a7b64a32d58555dd1b.
- Config آزمون L3DeadlineSigmaKPermille=180 و L3DeadlineCvReferencePermille=88 داشت.
- در تمام 5040 ردیف، NextArrivalUs و هویت Event/Flow بین Sigma روشن و خاموش یکسان ماند؛ در 1894 ردیف EligibleDeadlineUs تغییر کرد. بنابراین این Ablation فقط Transform بعد از Predictor را جدا کرده است.
- MAE و Hit-in-window در هر دو حالت Logic 3 ثابت ماند: MAE=10,941.25µs و Hit=99.76%.

| جهت | Sigma | Coverage | Active time در Forecast intervalها | p95 |
|---|---|---:|---:|---:|
| OUT | روشن | 33.57% | 7,119,400µs | 11,900µs |
| OUT | خاموش | 35.01% | 6,480,400µs | 10,300µs |
| IN | روشن | 30.86% | 7,510,000µs | 12,100µs |
| IN | خاموش | 32.13% | 6,900,800µs | 10,500µs |

**نتیجهٔ علّی در همین Replay:** Sigma به‌تنهایی Coverage را 1.44 واحد درصد در OUT و 1.27 واحد درصد در IN پایین آورده و Active time منتسب به Forecast intervalها را به‌ترتیب 639,000µs و 609,200µs بیشتر کرده است؛ p95 نیز در هر دو جهت 1600µs افزایش یافته است. خاموش‌کردن Sigma تمام افت را حذف نمی‌کند: L3 بدون Sigma هنوز نسبت به L1 در Coverage حدود 2.24pp در OUT و 2.00pp در IN پایین‌تر است. پس بخشی از تفاوت از مسیر پیش‌بینی/Expertهای خود Logic 3 می‌آید و بخش جداگانه‌ای از Sigma است.

کد Sigma Deadline را زودتر می‌برد؛ اما در رفتار کامل Poll، تغییر Deadline سراسری، Lead و Miss timeout باعث شده اندازه‌گیری واقعی Replay با Sigma روشن، Coverage کمتری و Active time بیشتری نشان دهد. این مشاهده از Ablation است، نه استنتاج صرف از علامت ریاضی Shift.

**وضعیت تصمیم:** هیچ Config یا Production behavior در این مرحله تغییر نکرد. نتیجه فقط علت را جدا می‌کند؛ T2 همچنان BLOCKED است و هیچ مجوزی برای بازگرداندن Anchor/Deadline-shift آزمایشی صادر نمی‌کند.

**CI برای HEAD 8c0723d33591a71fbadf34a7b64a32d58555dd1b:**
- Pattern Memory run 51825749234: هر سه Job سبز، از جمله Windows Golden چهار Logic.
- Logic 3 run 51825749243: Replay تولیدی و Sigma Ablation در Job ویندوز اجرا شدند و Assertion جداسازی Sigma PASS شد؛ بااین‌حال Job کلی سبز نیست. Portable suite به‌دلیل Guard جداسازی Logic 2 که تغییر قدیمی Helper WdnpGameBubbleL3BlendWithEvidenceMinN را نسبت به baseline c6ca4a9 گزارش می‌کند، FAIL شد. Job ویندوز نیز به‌دلیل همین Guard و خطاهای syntax-check در فایل‌های staged غیر GameBubble کامل نشد. این Failها PASS محسوب نمی‌شوند و از آزمون Ablation جدا ثبت می‌شوند.
- Local-layout include/staging و DNS cache bridge compile در همین Workflow موفق شدند.
---

### اصلاح Reset جهت‌دار State تکنیک‌ها — 2026-12-25

- نقص: WdnpGameBubbleTechFlowResetDirection در تست واحد پوشش داشت، اما دو مسیر Reset واقعی Flow آن را فراخوانی نمی‌کردند. در نتیجه State تکنیک‌های افزوده می‌توانست پس از Reset یک جهت باقی بماند.
- اصلاح Production در commit 42eb6d040513456f7b9c49c90382255fc4f4593c: فراخوانی Reset جهت‌دار به npgb_reset_direction_models (مسیر Logic 0/1/3) و npgb_l2_union_reset (مسیر مستقل Logic 2) افزوده شد.
- این Reset فقط State همان جهت را پاک می‌کند: Kalman، Conditional، Conformal، Hazard، BOCPD، Fixed-Share و Memory Expert. State جهت مقابل و فرمول‌ها/خروجی Predictor پایه تغییر نمی‌کنند. Resetهای قبلی و هیچ فایل یا قابلیتی حذف نشده‌اند.
- Guard جدید tests/check_gamebubble_tech_reset_wiring.py در commit 1ad8813f518d7bbad6a9e308cca0191becc8e4e5 اضافه شد؛ tests/run_portable.sh آن را از مسیر موجود tests/check_*.py اجرا می‌کند.
- وضعیت آزمون این اصلاح: در انتظار CI روی HEAD جدید. نتیجهٔ قبلی Workflowها مربوط به HEAD پیش از این اصلاح است و برای این تغییر PASS محسوب نمی‌شود.
- Full DLL build و Runtime واقعی Windows همچنان LOCAL-VERIFY هستند؛ Inventory ناقص CI اجازهٔ ادعای Build کامل نمی‌دهد.
---

### تصحیح مالکیت Reset تکنیک‌ها — 2026-12-25

- بازبینی دقیق‌تر نشان داد Reset جهتی از قبل در npgb_l3_reset برای مسیر مشترک Logic 0/1/3 و در npgb_l2_reset_direction_state برای مسیر Logic 2 وجود داشته است. بنابراین گزارش قبلی که این دو مسیر را فاقد Reset معرفی می‌کرد دقیق نبود.
- اصلاح قبلی Reset اضافی را در npgb_reset_direction_models و npgb_l2_union_reset نیز فراخوانی می‌کرد؛ این فراخوانی‌ها تکراری بودند. در commit b36d31e3491389cb33e4fae3b41f04e188e171e1 فقط Resetهای تکراری برداشته شدند و مالک یکتای Reset در هر مسیر حفظ شد.
- تست tests/check_gamebubble_tech_reset_wiring.py در commit af3d6313dd9a468c86b1047712efd9c54da4ef7d اصلاح شد تا مالک یکتا را در هر دو مسیر بررسی کند؛ همچنین نبود Reset سراسری و پاک‌نشدن جهت مقابل را کنترل می‌کند.
- این تصحیح هیچ Predictor، قابلیت، فایل داده یا فرمول Logic 0/1/2/3 را حذف یا تغییر نمی‌دهد. وضعیت CI برای HEAD جدید باید جداگانه بررسی شود.

---

### سخت‌سازی منبع دادهٔ T13 و تطبیق Replay با GBTR — 2026-12-25

- نقص کشف‌شده: نسخهٔ قبلی Harness برای train_traces و test_traces فقط وجود فایل و SHA-256 را بررسی می‌کرد؛ فایل دلخواه یا Trace ناقص با پسوند .gbtr می‌توانست از این مرحله عبور کند. همچنین CSVهای Replay صرفاً پوشش Logic/Direction را ثابت می‌کردند و به Packetهای Trace منبع متصل نبودند.
- اصلاح در tools/gamebubble_t13_acceptance.py، commit 47cbb1e9a19aeb1de5e2e6d3e830c7bb2d3d1f84: Parser فقط‌خواندنی GBTR v1 بر اساس قرارداد واقعی include/np/windivert_np_gamebubble_trace_format.h اضافه شد. Magic/Version/HeaderBytes/RecordBytes، Footer، اندازه و تعداد Recordها، Timestamp/Direction/Protocol و RecordsDropped=0 بررسی می‌شوند؛ Trace خالی، ناقص، خراب یا دارای Packet identity تکراری fail-closed رد می‌شود.
- همان اصلاح، تطبیق منبع را نیز اضافه کرد: برای هر held-out Session و هر Logic، Counter هویت (FlowId, Direction, TimestampUs) در Replay باید دقیقاً با Packetهای همان فایل GBTR برابر باشد؛ Packet گمشده، اضافی یا تغییرکرده رد می‌شود. قالب FlowId مطابق Writer واقعی Production که آن را با %u به‌صورت decimal می‌نویسد تفسیر می‌شود.
- Fixtureهای T13 در commit 47a061de465d5c33862464850b70d22987425c30 از فایل‌های متنی ساختگی به Containerهای واقعی GBTR v1 تغییر کردند؛ چهار Logic اکنون همان Packet stream را بازپخش می‌کنند و تفاوت Sessionها در FlowId منبع حفظ می‌شود.
- تست‌های منفی در commit fb10f95e95b7d88047d9acfd3a88db0d9c9fcdcd: رد Header غیر GBTR، Footer دارای dropped record، و Replayای که Packet آن در Trace منبع نیست. تست‌های قبلی و هیچ فایل/قابلیت Production حذف نشده‌اند؛ فرمول Predictorهای Logic 0/1/2/3 تغییر نکرده است.
- CI اولیه روی HEAD `fb10f95`، Job مربوط به Python را با `Ran 88 tests, FAILED (errors=1, skipped=3)` تمام کرد. تنها خطا در تست جدید `test_rejects_replay_rows_not_present_in_source_gbtr` بود: Parser به‌درستی mismatch منبع را با `AcceptanceError` رد کرد، اما تست به‌اشتباه انتظار داشت گزارش `passed=false` برگردد. در commit `e923474e2bca446a9d7483b0dd57c4e43e145c73` انتظار تست به Exception fail-closed اصلاح شد؛ رفتار Parser شل یا تغییر داده نشد.
- CI مربوط به HEAD کد `e923474e2bca446a9d7483b0dd57c4e43e145c73` سبز شد: Pattern Memory run `51839967230` و Logic 3 run `51839967273` هر دو تمام Jobها را با `success` تمام کردند. Python suite: `88 tests, OK (skipped=3)`؛ Windows Inventory gate، Golden چهار Logic، Portable GCC، MSVC regressions، syntax-check تمام سورس‌های staged، Local-layout include/staging و DNS cache bridge compile همگی موفق شدند. Build کامل DLL به‌دلیل محدودیت Inventory محلی همچنان اثبات نشده است.
- CI اولیه روی HEAD `fb10f95` یک خطای تستی داشت، نه خطای Parser: تست انتظار گزارش شکست داشت درحالی‌که Guard ساختاری به‌درستی Exception می‌دهد. این مورد در `e923474` اصلاح و همان رفتار fail-closed حفظ شد. Workflowهای HEAD مستندات `3fc9ed3b50cc7f14e087baef923759ab7e739cd5` برای تأیید تکراری در حال اجرا هستند.
- گام بعد: پس از CI، اگر Parser/Fixture سبز بود، تطبیق همین قرارداد با خروجی واقعی Windows و سپس اجرای T13 روی حداقل دو Session دیده‌نشده برای هر تکنیک ادامه می‌یابد. تا آن زمان T13 PENDING می‌ماند.

- CI روی HEAD مستندات `3fc9ed3b50cc7f14e087baef923759ab7e739cd5` نیز کاملاً سبز شد: Logic 3 run `51839984055` و Pattern Memory run `51839984047` هر دو success؛ Pattern Memory Python برابر `88 tests, OK (skipped=3)` و تمام Jobهای ویندوز/Portable موفق بودند. این نتیجه پیش از تست Extension در `6156543` است.

- CI کامل روی HEAD `6156543abdee650bcd0f0d82b0ce01283a406528`: Pattern Memory run `51840235812` و Logic 3 run `51840235799` هر دو با تمام Jobها `success` شدند. Python suite شامل `89 tests, OK (skipped=3)`؛ تست Extended GBTR نیز PASS شد. Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC Regression، syntax-check تمام سورس‌های staged، Local-layout include/staging و DNS cache bridge compile موفق بودند. HEAD مستندات فعلی `d9d25a06a15d3b3e380dfacfeb822cd7498a4eb3` است؛ Workflow Logic 3 تکراری آن هنگام ثبت در حال اجراست.

- تکرار CI روی HEAD نهایی مستندات `6c4729dce6959d9f0f201e86f68ec52e5e019441` نیز سبز شد: Pattern Memory run `51840499357` و Logic 3 run `51840499373` هر دو تمام Jobها را با `success` تمام کردند. Python `89 tests, OK (skipped=3)`، Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC regressions، syntax-check staged sources، Local-layout include/staging و DNS bridge compile همگی PASS شدند. بنابراین سخت‌سازی GBTR و تست Extension روی HEAD فعلی مستندات CI سبز دارند.

- CI روی HEAD مستندات `23465cd6f899545de9152919d9166a56713c8bbd` نیز سبز شد: Pattern Memory run `51840716630` و Logic 3 run `51840716632` هر دو تمام Jobها را با `success` تمام کردند. Python suite `89 tests, OK (skipped=3))، Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC regressions، syntax-check تمام سورس‌های staged، Local-layout include/staging و DNS bridge compile همگی PASS شدند. هیچ فایل Production یا فرمول Logic 0/1/2/3 در این مرحله تغییر نکرده است.

---

### هماهنگ‌سازی GBTR source validation با رفتار واقعی Replay — 2026-12-26

- بازبینی Writer واقعی `dll/np/windivert_np_gamebubble_trace.c:650-680` نشان داد `WdnpGbTraceRecord` هر packet معتبر را در Ring ثبت می‌کند و شرطی برای یکتایی `(FlowId, Direction, TimestampUs)` ندارد.
- بازبینی Reader/Tracker واقعی Replay در `tests/portable/gbtr_replay_io.c:100-130, 188-229` و مصرف آن در `tests/gamebubble_replay_all.c:600-620` نشان داد `gbtr_tracker_accept()` timestamp مساوی یا عقب‌رونده را برای هر کلید `(FlowId, Protocol, Direction)` به‌صورت عمدی Drop می‌کند؛ timestamp قبلی در Drop تغییر نمی‌کند.
- نقص Parser قبلی: `read_gbtr_packet_identity()` هر هویت تکراری را فساد Trace تلقی می‌کرد و تمام رکوردهای Trace را برای تطبیق با CSV Replay انتظار داشت. این با سیاست رسمی Replay ناسازگار بود و می‌توانست یک Capture معتبر با هم‌زمانی Producerها را به‌اشتباه رد کند.
- اصلاح در `tools/gamebubble_t13_acceptance.py`، commit `e9c40138846d5cb3ce066713b49d4756cca2b682`: Parser اکنون برای هر `(FlowId, Protocol, Direction)` آخرین Timestamp پذیرفته‌شده را نگه می‌دارد و رکوردهای `timestamp <= previous` را دقیقاً مانند Tracker تولیدی از مجموعهٔ مورد انتظار Replay کنار می‌گذارد؛ رکوردهای معتبر بعدی همچنان پذیرفته می‌شوند. اعتبارسنجی ساختار فایل، Footer، شمارش و `RecordsDropped=0` بدون تغییر باقی است.
- تست در `tools/tests/test_gamebubble_t13_acceptance.py`، commit `e4cd1bdc7d060d5372d23563d46a3eb8bd6014b6`: دنبالهٔ timestampهای `1000, 1000, 900, 1100` باید فقط `1000` و `1100` را به Replay تحویل دهد. این دقیقاً رفتار C tracker را قفل می‌کند.
- هیچ کد Production یا منطق Predictor/Logic 0/1/2/3 تغییر نکرده؛ فقط Parser پذیرش و تست آن اصلاح شده‌اند. نتیجهٔ CI روی HEAD جدید هنوز ثبت نشده و تا سبز شدن آن این اصلاح PASS اعلام نمی‌شود.
- گام بعد: اجرای CI روی HEAD جدید، بررسی تمام Jobها و رفع هر خطای Harness بدون شل‌کردن شروط پذیرش. سپس ادامهٔ تست‌های قابل‌حمل T13 با دادهٔ مصنوعی؛ دادهٔ واقعی همچنان باید از کاربر/اجرای محلی برسد.

- CI اصلاح Parser در HEAD `e4cd1bdc7d060d5372d23563d46a3eb8bd6014b6`: Pattern Memory run `51841619393` و Logic 3 run `51841619601` هر دو با تمام Jobها `success` شدند. Python `90 tests, OK (skipped=3)`؛ Windows Golden چهار Logic، Inventory، Portable GCC، MSVC Regression، Local-layout include/staging و DNS bridge compile همگی PASS.
- CI تکراری HEAD مستندات `85f05ce24f9bccf046486d6eaaa2fb9f6a8fc49b`: Pattern Memory run `51841669330` و Logic 3 run `51841669331` هر دو `success`؛ Python `90 tests, OK (skipped=3)` و Golden/Inventory موفق. بنابراین اصلاح Parser و تست آن روی HEAD فعلی مستندات نیز CI سبز دارند.


---

### سخت‌گیری عددی گزارش Pattern Memory در T13 — 2026-12-26

- نقص کشف‌شده در `validate_pattern_memory_report()`: مقایسهٔ مستقیم مقدارهای P50/P95 و شمارنده‌ها اجازه می‌داد `NaN` از شرط‌های `>=` و `>` عبور کند؛ برای Nodeهای Unpromoted نیز مقادیر عددی اصلاً اعتبارسنجی نمی‌شدند. در نتیجه یک گزارش JSON خراب می‌توانست بخشی از Gate پذیرش را دور بزند.
- اصلاح در `tools/gamebubble_t13_acceptance.py`، commit `64fe0435e7439e4d33b9687ea6652e6609dde027`: تمام P50/P95های Memory/Baseline باید عدد finite و non-negative باشند؛ Misses و False-Arms و Paired-Samples باید integer non-negative باشند. اعتبارسنجی ساختار عددی برای Nodeهای Unpromoted نیز انجام می‌شود، بدون آنکه معیار بهبود یا Eligibility آن‌ها تغییر کند.
- تست‌های منفی در `tools/tests/test_gamebubble_t13_acceptance.py`، commit `30520a1a385df4dc6687a822a4d0a2e27f04b379`: گزارش دارای NaN در Aggregate P50 و گزارش دارای NaN در Node غیرقابل‌ارتقا باید fail شوند. معیارهای فعلی P50/P95، حداقل Sample، Miss و False-Arm شل نشده‌اند.
- این تغییر فقط Harness و تست است؛ هیچ فایل Production، دادهٔ Pattern Memory یا فرمول Logic 0/1/2/3 تغییر نکرده است. CI روی HEAD کد `30520a1a385df4dc6687a822a4d0a2e27f04b379` سبز شد: Pattern Memory run `51842087994` و Logic 3 run `51842088022`؛ Python `92 tests, OK (skipped=3)` و تمام Jobهای Golden/Inventory/Portable/MSVC Regression/Include/DNS موفق شدند. تکرار روی HEAD مستندات `b1a0f63006aaa7b78910871d513ec91ec6226264` نیز سبز شد: runs `51842321768` و `51842321852`؛ Python ۹۲ تست با ۳ Skip و همهٔ Jobهای CI موفق.

- CI نهایی سخت‌گیری عددی در HEAD کد `30520a1a385df4dc6687a822a4d0a2e27f04b379`: Pattern Memory run `51842087994` و Logic 3 run `51842088022` هر دو `success`. Python `92 tests, OK (skipped=3)`؛ Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC regressions، syntax-check تمام سورس‌های staged، Local-layout include/staging و DNS bridge compile همگی PASS.

- CI تکراری روی HEAD مستندات `b1a0f63006aaa7b78910871d513ec91ec6226264`: Pattern Memory run `51842321768` و Logic 3 run `51842321852` هر دو تمام Jobها را با `success` تمام کردند. Python `92 tests, OK (skipped=3))، Windows Golden چهار Logic، Inventory، Portable GCC، MSVC Regression، syntax/staging و DNS bridge همگی PASS شدند.


---

### اعتبارسنجی نوع min_samples در گزارش Pattern Memory — 2026-12-26

- بازبینی Schema گزارش نشان داد `int(replay_report["min_samples"])` مقدار اعشاری مثل `100.9` را بی‌صدا به `100` تبدیل می‌کند؛ بنابراین مقدار threshold اعلام‌شده دقیقاً همان مقداری نبود که Gate استفاده می‌کرد.
- اصلاح در `tools/gamebubble_t13_acceptance.py`، commit `c9caf375a94582c2556649b9a9eefb6461003f8e`: `min_samples` اکنون باید JSON integer واقعی باشد؛ bool، float و string رد می‌شوند. حداقل مقدار ۱۰۰ بدون تغییر حفظ شده است.
- تست منفی در `tools/tests/test_gamebubble_t13_acceptance.py`، commit `de0ac63b013e2742dcef7769ab70c5133ad23d7d`: مقدار `100.9` باید با خطای Schema رد شود، نه اینکه truncate شود.
- این تغییر فقط Harness و تست است؛ هیچ فایل Production، Pattern Memory binary یا فرمول Logic 0/1/2/3 تغییر نکرده است. CI روی HEAD کد `de0ac63b013e2742dcef7769ab70c5133ad23d7d` سبز شد: Pattern Memory run `51842627866` و Logic 3 run `51842627800`؛ Python `93 tests, OK (skipped=3)` و همهٔ Jobهای Golden/Inventory/Portable/MSVC Regression/Include/DNS موفق شدند.

- CI نهایی Schema مربوط به `min_samples` روی HEAD کد `de0ac63b013e2742dcef7769ab70c5133ad23d7d`: Pattern Memory run `51842627866` و Logic 3 run `51842627800` هر دو success. Python `93 tests, OK (skipped=3))، Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC regressions، syntax/staging و DNS bridge compile همگی PASS.

- CI تکراری روی HEAD مستندات `81488f1c83052a6741e99aa0bac510a971cddb69`: Pattern Memory run `51842816459` و Logic 3 run `51842816454` هر دو تمام Jobها را با `success` تمام کردند. Python `93 tests, OK (skipped=3)`، Windows Golden چهار Logic، Inventory، Portable GCC، MSVC Regression، Local-layout include/staging و DNS bridge compile همگی PASS.

- Scope audit با GitHub Compare از HEAD قبلی `268252533ccf2b2ae9ea1b5e2472b3d1ae49906f` تا HEAD `0afb6d0e54b235dfc1744c3e8bda1eab82712e63` تأیید کرد فقط همین سه فایل تغییر کرده‌اند: `tools/gamebubble_t13_acceptance.py`، `tools/tests/test_gamebubble_t13_acceptance.py` و `GameBubble-WorkOrderg.md`. هیچ فایل Production C/H، فایل Config یا دادهٔ Memory تغییر نکرده است.

- CI نهایی روی HEAD مستندات و Scope Audit `acbac16157eb097b332abda04bf4cdb56d687ce5`: Pattern Memory run `51843067931` و Logic 3 run `51843067923` هر دو تمام Jobها را با `success` تمام کردند. Python `93 tests, OK (skipped=3))، Windows Golden چهار Logic، Inventory gate، Portable GCC، MSVC Regression، syntax-check staged sources، Local-layout include/staging و DNS bridge compile همگی PASS. بنابراین آخرین HEAD مستندات نیز CI سبز دارد.

- CI روی آخرین HEAD مستندات پیش از این ثبت `b4fb75b8e17be5abf53bbb9c50ae2a4b918877c6` نیز کاملاً سبز شد: Pattern Memory run `51843337613` و Logic 3 run `51843337615` هر دو `success`؛ Python `93 tests, OK (skipped=3))، Windows Golden چهار Logic، Inventory، Portable GCC، MSVC Regression، Include/staging و DNS bridge همگی PASS.


---

### بازبینی وضعیت شاخه و CI پیش از ادامه — 2026-12-26

- شاخه از GitHub به‌صورت مستقیم بررسی شد؛ HEAD فعلی `f8daadbd69b5bfcfdc4d7a98e5a0e187f85233e7` است.
- Compare از آخرین HEAD کد T13 یعنی `de0ac63b013e2742dcef7769ab70c5133ad23d7d` تا HEAD فعلی، ۶ کامیت جلوتر و فقط شامل تغییرات همین فایل `GameBubble-WorkOrderg.md` است؛ هیچ فایل Production یا تست در این فاصله تغییر نکرده است. بنابراین کد اجرایی T13 همان نسخهٔ قبلاً اعتبارسنجی‌شده است و این بازبینی را به‌عنوان پیاده‌سازی جدید کد گزارش نمی‌کنیم.
- CI دقیق HEAD فعلی بررسی شد: Pattern Memory run `51843555533` با هر سه Job موفق (`windows-inventory-gate`، `pattern-memory-tests`، `gamebubble-windows-golden`) و Logic 3 run `51843555485` با هر چهار Job موفق (`GameBubble regressions (MSVC)`، `Local-layout include and staging validation (MSVC)`، `Portable Logic 3 math tests (GCC)`، `DNS cache bridge compile (MSVC)`) پایان یافتند.
- لاگ Python CI صریحاً `Ran 93 tests` و `OK (skipped=3)` را نشان می‌دهد. نتیجهٔ موفق Jobهای فوق مربوط به همین HEAD مستندات است.
- این CIها Build کامل DLL را اثبات نمی‌کنند؛ Build کامل x64 Release و اجرای Runtime روی چیدمان محلی همچنان `LOCAL-VERIFY` باقی می‌ماند.
- تصمیم ادامه: T2 همچنان BLOCKED می‌ماند و Anchor/Deadline-shift برنمی‌گردد. T13 نیز تا دریافت حداقل دو Session واقعیِ دیده‌نشده با دادهٔ Train/Test و sidecarهای معتبر PENDING می‌ماند؛ تست‌های مصنوعی فقط صحت Harness را می‌سنجند و جای قبولی عملکردی واقعی را نمی‌گیرند. در این بازبینی هیچ تغییر Production یا Predictor انجام نشد.


### اصلاح مغایرت Gate فعال T2 با وضعیت BLOCKED — 2026-12-26

- بازبینی Config نشان داد با وجود BLOCKED بودن پذیرش T2، Loader مقدار EnableStableTickAnchor=TRUE را به‌عنوان Default می‌ساخت و تمام INIهای همراه نیز 1 داشتند؛ در نتیجه Anchor با SpinMode>0 فعال می‌شد. این با تصمیم «تا پذیرش عملکردی خاموش بماند» سازگار نبود.
- برای حفظ Guard افزایشیِ مسیرهای محافظت‌شده، خطوط تاریخی Default و CFG_BOOL دست‌نخورده باقی ماندند. Override افزایشی در انتهای WinDivertNpConfigDefaults مقدار مؤثر را FALSE می‌کند؛ پس از CFG_BOOL نیز اگر کلید در INI وجود نداشته باشد، مقدار FALSE اعمال می‌شود. وجود کلید صریح، مقدار آن را حفظ می‌کند؛ بنابراین EnableStableTickAnchor=1 همچنان Opt-in معتبر است. تمام پروفایل‌های همراه مقدار 0 دارند.
- تست Loader واقعی اکنون Default خاموش و Opt-in صریح را بررسی می‌کند. مسیر Tick، Schedulerها، منطق Logic 0/1/2/3، SpinMode و EnableStableTickFallback تغییر نکردند.
- T2 همچنان از نظر عملکردی BLOCKED است؛ این تغییر فقط جلوی اجرای ناخواستهٔ قابلیت تأییدنشده را می‌گیرد و ادعای قبولی با دادهٔ مصنوعی نمی‌کند.


### نتیجهٔ CI پس از اصلاح افزایشی T2 — HEAD `87d006c6b2a8e4613df8bd2af33ab8bbf72abdc5` — 2026-12-26

- یک اجرای میانی روی HEAD قبلی `3889cb5` در `check_gamebubble_logic2_isolation.py` شکست خورد، چون تغییر مستقیم خطوط محافظت‌شدهٔ Config/Header با قاعدهٔ additive-only ناسازگار بود. تست تضعیف یا حذف نشد.
- اصلاح نهایی `87d006c` خطوط محافظت‌شده را دقیقاً حفظ کرد و فقط Overrideهای افزایشی اضافه کرد. Portable Logic 3 math tests (GCC) روی همین HEAD با success تمام شد؛ Pattern Memory tests، DNS cache bridge compile (MSVC) و windows-inventory-gate نیز success هستند.
- در Job مربوط به GameBubble regressions (MSVC)، تست «Compile production NP config loader with strict validator» با success تمام شد؛ این تست Default خاموش و Opt-in صریح T2 را از طریق Loader واقعی بررسی می‌کند.
- هنگام ثبت این یادداشت، GameBubble regressions (MSVC)، GameBubble Windows golden و Local-layout include/staging هنوز در حال اجرا هستند؛ پس کل CI را هنوز PASS اعلام نمی‌کنیم.
- این CIها جای Build کامل DLL و Runtime روی چیدمان محلی Windows را نمی‌گیرند؛ آن مرحله همچنان LOCAL-VERIFY است. T2 عملکردی همچنان BLOCKED و T13 با دادهٔ واقعی همچنان PENDING است.


### آماده‌سازی پروفایل محلی برای جمع‌آوری Trace واقعی — 2026-12-26

- فایل واقعی `np_config I Using  This Confige.ini` بررسی شد؛ کلیدهای `TrafficTraceEnabled`، `TrafficTraceDirectory`، `PatternMemoryInboundMode`، `PatternMemoryOutboundMode`، `PatternMemoryColdArm`، `PatternMemoryDatabasePath` و تنظیمات مرتبط از قبل وجود داشتند؛ بنابراین کلید تکراری به انتهای فایل اضافه نشد.
- برای Capture-only و جلوگیری از هرگونه دخالت Pattern Memory در Session جمع‌آوری، `TrafficTraceEnabled=1` و مسیرهای خالی حفظ شدند؛ مقدارهای IN/OUT Mode از 2 به 0 و `PatternMemoryColdArm` از 1 به 0 تغییر کردند. هیچ تنظیم Logic 0/1/2/3 یا کد Production تغییر نکرد.
- تغییر Config در commit `0e2edce47f7f45c8205812c4c8eb3c46809eb252` ثبت شد. Build و Runtime محلی با این پروفایل هنوز توسط کاربر اجرا و تأیید نشده است.


---

### تکمیل اتصال Trainer دوره‌ای Native — 2026-12-26

- کامیت‌های f4548bb71fb7cd8aaba9171aabf84308c47764c4 و 786db3cdbf863582818e95a462c3aabf0007ba86 مسیر Native BuildCandidateEx را به TrainingThread متصل کردند؛ Writer جدید پیش از آموزش فعال می‌شود و مسیر فایل آن صریحاً به Trainer داده می‌شود تا از Scan کنار گذاشته شود.
- WdnpGbMemoryTrainerValidateTrace از قبل Recovery سازگار با Python برای Trace بدون Footer داشت؛ Gate اضافهٔ gbmt_has_complete_footer آن را بی‌دلیل رد می‌کرد. این Gate حذف شد: Trace تاریخی بدون Footer تا آخرین Record کامل بازیابی می‌شود و Tail ناقص کنار گذاشته می‌شود. Trace فعال هرگز خوانده یا Hash نمی‌شود.
- Storage quota در مسیر شروع برنامه و همهٔ خروج‌های Trainer فعال است. فقط Trace/Baselineهای متعلق به GameBubble و از قدیمی‌ترین حذف می‌شوند و در junk manifest ثبت می‌شوند؛ دیتابیس اصلی/Candidate حذف نمی‌شوند. شکست آموزش Candidate را Publish نمی‌کند، اما اگر پوشه از 512 MiB عبور کند Housekeeping مستقل از نتیجه می‌تواند قدیمی‌ترین Artifactهای مدیریت‌شده را Retire کند.
- مسیر Python subprocess در windivert_np_gamebubble_memory.c وجود ندارد؛ دو helper باقی‌ماندهٔ بلااستفادهٔ Command/Status قدیمی حذف شدند. ابزارهای Python فقط برای Rebuild/Replay آفلاین باقی می‌مانند.
- تست Windows Native، Trace footerless با ۳ بایت Tail ناقص، Trace فعالِ مستثناشده، برابری تعداد Node و Eligible با Python، Idempotence و Merge افزایشی را بررسی می‌کند. CI run 51872329942 روی HEAD 786db3c، هر دو Job (portable-trainer و native-windows-compile) را با success تمام کرد؛ تست Native/Python و Wiring PASS شدند.
- در commit a3c6d82f7f07a4539a43437c0c19fc5e3be67b39، Workflow تکمیل شد تا علاوه بر Trainer، Translation Unitهای واقعی windivert_np_gamebubble_memory.c و windivert_np_gamebubble.c را نیز با MSVC کامپایل کند. اجرای این گسترش CI در انتظار است.
- LOCAL-VERIFY: Build کامل Release|x64 روی Layout واقعی کاربر و Runtime دو چرخهٔ ۱۰ دقیقه‌ای، Restart/Kill و تأیید اینکه Traceهای ورودی در شکست آموزش حذف نمی‌شوند. این مورد را CI مستقل Trainer جایگزین نمی‌کند.
- هیچ فرمول پیش‌بینی Logic 0/1/2/3، مسیر QoS/NP یا رفتار Packet تغییر نکرده است.

- اجرای توسعه‌یافتهٔ CI در run `51872622088`، تست Native/Python را PASS کرد اما کامپایل `windivert_np_gamebubble_memory.c` به‌علت نبودن `/I dll` در فرمان مستقل شکست خورد (`config/windivert_control_center.h`). این نقص فقط در فرمان CI بود؛ include path مطابق `$(ProjectDir)` به `/I dll` اصلاح شد. اجرای تأییدی بعد از این اصلاح هنوز Pending است.

- اجرای تأییدی CI روی HEAD `f6665ab` سبز نشد: Pattern Memory Python tests PASS شدند، اما Portable GBTR replay به‌علت Stub قدیمی `WdnpGbMemoryTrainFromTraceDirectoryEx` و API جدید Ex2 لینک نشد؛ golden probeها نیز Stub Trainer را لازم داشتند. Stubهای تست به‌روزرسانی شدند تا Pattern Memory خاموش در Golden/Replay باقی بماند و Trainer واقعی جداگانه تست شود. کامپایل مستقل MSVC هم به‌خاطر مسیر Stub `config/windivert_control_center.h` متوقف شد؛ `/I tests/portable/win32-stubs` اضافه شد. CI تأییدی بعد از این اصلاحات Pending است.

- کامپایل مستقل MSVC برای `windivert_np_gamebubble.c` در Workflow Trainer به‌دلیل نبودن `windivert_np.h` در `include/np` متوقف شد؛ این هدر در GitHub tree زیر `np-c/` قرار دارد و نباید Source/Local Layout برای تطبیق با GitHub جابه‌جا شود. کامپایل Worker از قبل در Job مستقل `GameBubble regressions (MSVC)` انجام می‌شود؛ فرمان تکراری از Workflow Trainer حذف شد و فقط `windivert_np_gamebubble_memory.c` در آن Job مستقل کامپایل می‌شود.

- در CI run `51873656111`، C/Python Trainer tests PASS شدند؛ کامپایل `windivert_np_gamebubble_memory.c` نیز انجام شد اما Warning یک helper بلااستفادهٔ قدیمی و سپس Wiring assertion قدیمی (فرمت فراخوانی قبلی و فرض quota فقط پس از Publish) را نشان داد. Helperهای باقی‌ماندهٔ command-line که فقط به مسیر حذف‌شدهٔ Python تعلق داشتند حذف شدند و Wiring test با API Native، Timeout، Startup/Exit quota و نبودن helperهای legacy هم‌راستا شد. اجرای تأییدی بعد از این اصلاح Pending است.

- Reset دادهٔ دوره‌ای: Native Trainer برای Traceهای تازه‌مصرف‌شده `gbmem-manifest.candidate` می‌نویسد. Memory فقط پس از Publish اتمیک GBPM، Manifest را با Manifest قبلی Merge می‌کند و BIN/CSVهای ثبت‌شده را در `traffic-trace-junk.log` ثبت و Retire می‌کند. فایل فعال با مسیر کامل مستثناست. Manifest تجمعی برای Retryهای duplicate نگه داشته می‌شود؛ Retry دیتابیس را Decay یا Generation را تغییر نمی‌دهد، ولی Trace تکراریِ دوباره‌ظاهرشده را پاک‌سازی می‌کند.
- تست Native Runtime اکنون `windivert_np_gamebubble_memory.c` به‌همراه `windivert_np_gamebubble_memory_trainer.c` و `windivert_np_gamebubble_trainer_core.c` را لینک می‌کند؛ اجرای Python و `NP_GBPM_BUILDER` از Runtime حذف شده‌اند. تست، حذف BIN/CSV پس از Publish، idempotence در duplicate retry، Trace بدون Footer، و junk/quota status را می‌سنجد.

- اجرای Windows Pattern Memory در HEAD `24239a5`، Goldenهای Logic 0/1/2/3 و T6 را PASS کرد و تست‌های Python روی Windows خطای جدیدی در C runtime integration نشان دادند: C4456 در Trainer Core، C4701 برای Footer و دو تست Runtime که هنوز فقط memory.c را لینک می‌کردند. Shadow variable تغییر نام یافت، Footer صفر-مقداردهی شد، و هر دو runtime harness اکنون Native Trainer/Core را نیز لینک می‌کنند. اجرای تأییدی بعد از این اصلاح Pending است.

- در اجرای Windows، Goldenها PASS شدند؛ `test_gbmem_c_runtime` ابتدا دو هشدار سخت‌گیرانهٔ MSVC (`C4456` و `C4701`) را در Trainer Core/Trace parser گرفت و `test_gbmem_runtime` نیز به‌دلیل استفاده از نام متغیر `ROOT` به‌جای `root` شکست خورد. متغیر سایه‌انداز تغییر نام یافت، شمارندهٔ Trace مقداردهی اولیه شد و مسیرهای harness اصلاح شدند. اجرای نهایی هنوز در انتظار CI است.

- Native Runtime test در CI پس از دو اصلاح قبلی اجرا شد: تست Loader و concurrent readers PASS شد؛ تست Trainer هم آموزش Native، حذف BIN/CSV، retry بدون تغییر Generation و وضعیت‌های `consumed_files=1`/`deleted_files=2` را PASS کرد. تنها شکست در ساخت fixture مربوط به Quota بود، چون تست پوشهٔ `archive` را پیش از ساخت فایل sparse ایجاد نکرده بود؛ خود Trainer/Retirement خطا نداشت. Fixture اکنون پوشه را صریح می‌سازد؛ CI مجدد در انتظار است.

- در اجرای CI بعد از اصلاح Quota fixture، Goldenهای Logic و T6 PASS شدند؛ Python test suite نیز PASS شد. Native Runtime step قبل از اجرا به‌دلیل import path در اجرای مستقیم `python tools/tests/test_gbmem_c_runtime.py` متوقف شد (`ModuleNotFoundError: tools`). اسکریپت اکنون ریشهٔ Repository را صریحاً به `sys.path` اضافه می‌کند تا هم اجرای مستقیم و هم unittest discovery معتبر باشد. CI مجدد Pending است.

## وضعیت نهایی Native Pattern Memory / Step 3

- <DONE> حذف کامل اجرای Python از مسیر Runtime در `windivert_np_gamebubble_memory.c`: هیچ `python.exe`، `CreateProcessW` یا `gbmem_rebuild` باقی نمانده است.
- <DONE> اتصال Native `BuildCandidateEx` به `TrainingThread` ده‌دقیقه‌ای؛ Trace فعال صریحاً از ورودی Trainer مستثنا می‌شود.
- <DONE> Timeout/Cancel نرم با رویداد مستقل؛ Deadline پیش‌فرض Trainer برابر 300 ثانیه و مسیر Shutdown برابر 5 ثانیه است. پس از Deadline، Candidate منتشر نمی‌شود.
- <DONE> Recovery رکوردهای کامل Trace بدون Footer؛ رکورد ناقص انتهایی نادیده گرفته می‌شود.
- <DONE> Manifest اتمیک برای Traceهای تازه‌مصرف‌شده؛ پس از Publish موفق GBPM، Manifest ادغام و BIN/CSV مصرف‌شده در `traffic-trace-junk.log` ثبت و Retire می‌شود. Retry تکراری Decay/Generation را تغییر نمی‌دهد.
- <DONE> Status شامل تعداد Trace، رکوردهای خوانده/ردشده، Nodes، Eligible Nodes، تعداد فایل مصرف‌شده/حذف‌شده، Decay و علت خروج.
- <DONE> Quota شروع Runtime و همهٔ خروج‌های Trainer؛ فقط Artifactهای مدیریت‌شده حذف می‌شوند و دیتابیس اصلی/Candidate مستثنا هستند.
- <DONE> تست MSVC Native Runtime شامل Loader، concurrent readers، Native training، footerless recovery، duplicate retry، retirement و quota؛ تست‌های Python و Portable GCC نیز سبز شدند.
- <DONE> Goldenهای تولیدی Logic 0/1/2/3 و All-Logic T6 bit-identical هستند؛ منطق پیش‌بینی تغییر نکرده است.

### تأیید CI نهایی

- Commit: `3de3079de1fc78b04b6e3647d53294b04362c2ab`
- [GameBubble Pattern Memory Python Tests — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51876258799)
- [GameBubble portable trainer core — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51876254342)
- [GameBubble Logic 3 tests](https://github.com/amirali1379-pixel/np/actions/runs/51876258786): Portable Logic 3، DNS bridge، Local-layout include/staging و MSVC syntax-check سبز هستند. Job تجمیعی `GameBubble regressions` در مرحلهٔ مستقل idle/reseed به خطاهای staging در `windivert_mt_shard.c` و `windivert_np_config.c` رسید (تعریف‌های type در GitHub staging موجود نیستند). این Sourceها برای تطبیق با ساختار ناقص GitHub جابه‌جا/تغییر داده نشدند.
- Full DLL build به‌دلیل Inventory Gate عمداً اجرا نشد؛ محیط GitHub فایل‌های Local-only پروژهٔ ویندوز را ندارد. بنابراین Build نهایی `Release|x64` روی درخت محلی واقعی کاربر هنوز باید آنجا تأیید شود؛ این مورد را PASS اعلام نمی‌کنم.


## Trainer memory and cancellation hardening — 2026-12-26

- [x] Trie construction is bounded while building: a 16,384-candidate-per-direction Space-Saving heap feeds an exact second-pass ranking capped at 4,096 nodes per direction. Orphan candidates are removed before the statistics pass in both C and Python.
- [x] wdnp_gbt_node no longer embeds children[384]. In-memory child links are sorted sparse (edge, node_index) pairs with a maximum of 384 entries per node. The portable C harness asserts sizeof(wdnp_gbt_node) <= 256.
- [x] GBPM v6 disk compatibility is unchanged: serialized node records remain 394 little-endian 32-bit words. Save/load and the Windows memory-trainer adapter translate between sparse in-memory links and the fixed v6 child slots.
- [x] Hard input bounds: 1,500,000 records total and 2,000,000 histogram entries. Oversized traces are rejected before record allocation. Trace input is read in 4,096-record chunks.
- [x] Cancellation callback checks are inside trace chunk reads, sorting/build passes, and merge traversal. Runtime stop-event/deadline is wired into the callback.
- [x] Python builder mirrors the bounded candidate policy and exact final Top-K pass. Native/Python differential checks compare semantic child edges rather than process-local node indexes.
- [x] tools/run_local_verify.ps1 preserves the complete Windows verification suite, runs the local source-inventory gate before Release|x64 build, includes native trainer/MSVC differential and memory-wiring tests, and leaves RESULT=PASS/FAIL as the final line of local-verify.log.

### Verified results

- Portable stress: **1,500,000 records**, **8,192 final nodes**, **24,786 histogram entries**; peak RSS **254,636 KB**, below the 262,144 KB (256 MiB) ceiling by **7,508 KB**.
- Cancellation: build cancellation **0 ms**; merge cancellation **0 ms** after 3 callback polls.
- Bounded Space-Saving vs exact Top-K on the deterministic overflow fixture: exact **8,192**, online **8,192**, overlap **5,359**, missed **2,833**, extra **2,833**, precision **65.42%**, recall **65.42%**. Python and native C outputs match; the approximation delta is explicitly measured rather than hidden.
- GCC C/Python trainer differential, GBPM v6 codec, native merge parity, and decay checks: **PASS**.
- MSVC native trainer/core and memory-integration compile: **PASS**.
- Full GameBubble/Logic 3 regression suite, portable Logic 3 math, local-layout include/staging checks, and PowerShell syntax validation: **PASS**.
- Full WinDivert DLL Release|x64 build remains intentionally skipped in GitHub because the checkout lacks the local-only project inventory. Run tools/run_local_verify.ps1 on the real Windows project tree to perform that build; it has not been claimed as passed here.

CI:
- [Portable trainer, 1.5M stress, RSS, cancellation, Top-K delta, C/Python and GBPM v6 — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51966351937)
- [GameBubble regressions, Logic 3, local-layout and Windows syntax checks — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51966114341)


## Trainer histogram pressure and backlog draining — 2026-12-26

- [x] Histogram insertion no longer fails training when distinct raw gaps grow. Exact microsecond bins are retained while the budget is below 50% of the 2,000,000-entry ceiling. Under pressure, new gaps are rounded to 64-us resolution and folded into the nearest existing per-node bin. A reserve remains for first bins on candidate nodes. The Python trainer applies the same pressure-only policy; ordinary low-cardinality traces retain exact gap values.
- [x] Native C build no longer rejects an aggregate backlog above 1,500,000 records. It reads each trace in at-most-1,500,000-record windows, sorts/processes/releases one window at a time, then repeats the bounded read for exact histogram/support collection. This also handles a single trace larger than the former per-build ceiling.
- [x] Python burst collection now processes oversized trace files in the same bounded record windows. The aggregate-record hard rejection was removed; each source trace keeps one session identity across its windows.
- [x] Windows trace discovery sorts validated sealed files by ftLastWriteTime ascending before passing them to the core, so older traces are trained first. Existing trace hashes and consumed-manifest behavior remain intact.
- [x] Regression coverage includes 3 × 500,000 jittered records (±1,500 us), a single 4,000,000-record trace, a Python oversized-file chunk test, and the existing C/Python/GBPM v6 checks.

### Verified test output

Portable trainer CI on commit 9dbeed5324bf6d6c08698eedcc2064b06cb072f9:

- Ordinary 1,500,000-record stress: PASS records=1500000 nodes=8192 histogram_entries=24786 peak_rss_kb=68652 cancel_ms=0
- Jitter regression, 3 × 500,000 records: JITTER_PASS records=1500000 nodes=8192 histogram_entries=813210 peak_rss_kb=88732 cancel_ms=0
- Single-file 4,000,000-record backlog: BACKLOG_PASS records=4000000 nodes=80 histogram_entries=8080 peak_rss_kb=73540 cancel_ms=0
- Bounded candidate comparison: exact=8192, online=8192, overlap=8192, missed=0, extra=0, precision=100%, recall=100%.
- GCC C/Python differential and GBPM v6 codec/merge acceptance: **PASS**.
- MSVC native trainer + memory integration compile: **PASS**.
- Python trace/trie/replay tests, Windows Pattern Memory runtime tests, offline GBPM wrapper, and Logic 0/1/2/3 bit-identical golden probes: **PASS**.

CI:
- [Portable trainer — 4M backlog, jitter, RSS, C/Python, GBPM v6 — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51969468762)
- [Pattern Memory Python + Windows runtime + Logic 0/1/2/3 golden — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51969473201)

The complete WinDivert DLL Release|x64 build was not run in GitHub because the checkout lacks the local-only project inventory; the inventory gate passed as designed. Native trainer and memory-integration MSVC compilation did pass.


## Full-capacity database merge regression — 2026-12-26

- اصلاح C روی شاخه بررسی شد: سقف موقت `gbt_merge_node` برابر `2 * 4096 * 4 + 1` (یعنی 32769) است، نه 8193؛ بنابراین Union دو دیتابیس کامل پیش از مرحلهٔ prune قطع نمی‌شود.
- `gbt_prune_merged` در C هم Parent و هم Suffix را در closure نگه می‌دارد و سپس Child/Suffix را با ترتیب canonical بازسازی می‌کند.
- مسیر Python در `_prune_database_nodes` اصلاح شد تا Node فقط وقتی باقی بماند که Parent و Suffix context آن نیز در مجموعهٔ انتخاب‌شده باشند؛ وابستگی‌ها از عمق کم به زیاد بررسی می‌شوند.
- تست جدید `tests/portable/full_merge_test.c` دو دیتابیس 8192-Node را سه دور پیاپی Merge می‌کند؛ پس از هر دور GBPM ذخیره و دوباره Load می‌شود و تعداد Node و `eligible_nodes > 0` بررسی می‌شود.
- `tests/portable/test_core.py` همان سه دور را برای Python `merge_databases` نیز اجرا می‌کند و نتیجه را بعد از Save/Reload بررسی می‌کند.
- اصلاح C در commit `c5b1d392b40f4fb41af7b019980d88a4c653942f` ثبت شده است؛ تغییر شامل حذف سقف 8193 و اصلاح Parent/Suffix prune است.
- تست full-merge به انتهای `test_core.py` منتقل شد تا fixture بزرگ Python روی اندازه‌گیری peak RSS تست‌های قبلی اثر نگذارد.
- تأیید CI روی commit کد `3625a4169fd55be5755441a2d293f6e970f2820a`: [GameBubble portable trainer core — PASS](https://github.com/amirali1379-pixel/np/actions/runs/51995501467). GCC C/Python differential، سه Merge کامل C و Python، Save/Reload پس از هر دور، GBPM v6 acceptance و MSVC Native trainer/memory compile همگی PASS شدند.
- خروجی سه دور Native: `nodes=8192 eligible=8192` در هر سه دور. خروجی Python نیز سه دور Save/Reload را با `eligible_nodes > 0` PASS کرد. Stress عادی، jitter، backlog چهارمیلیونی و Top-K differential هم PASS ماندند.
