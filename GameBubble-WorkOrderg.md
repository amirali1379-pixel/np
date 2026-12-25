# دستور کار اجرایی: ارتقای GameBubble و Pattern Memory (نسخه ۳)

ریپو `amirali1379-pixel/np`، شاخه `feat/np-gamebubble-full-coexistence`، مبنا کامیت `825c3f0`.

## ۰. قرارداد کار

1. تسک‌ها را به ترتیب `P0` و بعد `T0` تا `T13` انجام بده. هر تسک یک کامیت جدا. تا تست تسک سبز نشده، سراغ بعدی نرو.
2. قبل از هر تغییر، تابع را با نام پیدا کن. اگر کد با توضیح این سند فرق دارد، **متوقف شو و گزارش بده**؛ خودت حدس نزن.
3. هیچ‌کدام از Logic 0/1/2/3 نباید بدتر شود. تغییر مجاز در رفتار فقط: Fix باگ‌های T1 تا T5 و قابلیت‌هایی که کلیدشان `2` است.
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

## به‌روزرسانی پس از اصلاح تست‌های T6 — HEAD `43a0ce8b7133012b9aa7eb022ba75331954bf122`

اصلاحات تستی روی همان semantics جدید T6 انجام شد؛ هیچ Assertion مربوط به صحت Loader یا پیش‌بینی حذف نشده است:

- Merge decay: تست‌ها اکنون Trace SHA256 واقعی دارند؛ تست مقایسهٔ Incremental با Full Rebuild صریحاً decay=1000 می‌خواهد، چون مقایسهٔ Histogram بعد از decay=900 با Full Rebuild از نظر ریاضی برابر نیست.
- Prefix replay: Root در دادهٔ چندقله‌ای طبق قانون T6 می‌تواند Eligible شود؛ انتظار تست به خروجی واقعی خوشهٔ غالب تغییر کرد.
- Suffix fallback: Fixture از ۶ Flow با تقسیم ۵۰/۵۰ به ۱۳ Flow با نسبت ۱۰/۳ تغییر کرد تا Node میانی طبق شرط حداقل ۲۵٪ دو خوشه نشود و واقعاً غیر Eligible بماند؛ Child انتهایی همچنان نمونهٔ مستقل کافی دارد.
- C legacy v4/v5: Fixture مخصوص با Root ناپایدار و Child پایدار ساخته شد؛ انتظار Runtime حفظ شد، بدون دست‌کاری Loader یا Prediction.
- CI روی HEAD `43a0ce8`: `pattern-memory-tests` سبز (۵۲ تست)، `windows-inventory-gate` سبز، و تمام Jobهای Workflow Logic 3 سبز شده‌اند. `gamebubble-windows-golden` هنوز در حال اجراست؛ نتیجهٔ نهایی Windows Golden هنوز اعلام نمی‌شود.

**T6 هنوز تکمیل نیست.** الگوریتم دوخوشه‌ای و decay در کد هستند، اما دو الزام Work Order هنوز باید تکمیل و تست شوند: رد کردن Session با Drop rate بیشتر از ۱٪ همراه دلیل دقیق در status؛ و آزمون پنج‌بارهٔ تکرار یکسان که Node count و اندازهٔ GBPM را ثابت نگه دارد. تا این دو مورد و Windows Golden سبز نشوند، T6 و انتشار Gateway بسته نمی‌شوند.

---
## ثبت بازبینی پس از T5 — HEAD `84c2c9fd37d90fe87d4f5b9518ff47749e0268c4`

این یادداشت وضعیت واقعی آخرین CI را جایگزین ادعای قبولی قبلی نمی‌کند؛ آن را محدود و دقیق می‌کند:

- آخرین CI روی HEAD فعلی سبز نیست: Pattern Memory run `51798031709` و Logic 3 run `51798031680` هر دو Fail شده‌اند.
- در Pattern Memory، ۳ Fail و ۱ Error در Python ثبت شده: Merge تستی بدون Trace identity، Prefix replay، Suffix fallback و Error مربوط به Merge decay. Windows Golden نیز در تست C، Loader نسخهٔ v4 را رد کرده است (`test_load_fail_closed_logic_masks_reload_and_concurrency`, line 401).
- در Portable Logic 3، Safety assertion سناریوی noisy با MAE مرجع `1485.56` در برابر `1487.44` شکست خورده است. چون مقایسهٔ فایل‌ها از آخرین مبنای سبز `f562341` تا HEAD فعلی فقط فایل‌های Python/تست را نشان می‌دهد و هیچ فایل Predictor C را تغییر نداده، این Fail را فعلاً به T5 نسبت نمی‌دهیم؛ باید با اجرای مجدد مبنای سبز و HEAD در همان Workflow تشخیص داده شود.
- بنابراین وضعیت T5 در این HEAD **قبولی نهایی ندارد**؛ برچسب «CI سبز» در ردیف T5 تا رفع موارد بالا معتبر نیست. T3/T4 نیز به‌دلیل وابستگی به این Branch، فعلاً فقط «پیاده‌سازی‌شده، نیازمند CI سبز مجدد» محسوب می‌شوند.
- تا این ثبت، هیچ تغییری در فرمول پیش‌بینی Logic 0/1/2/3 انجام نشده است. هر اصلاح بعدی باید در لایهٔ فایل/Trainer/Memory باشد و تست Regression موجود را حفظ کند.

### خطاهای باز برای رفع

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
| T2 — Anchor/Deadline shift | متوقف؛ نیازمند تطبیق سند با کد | بررسی دوبارهٔ کد فعلی نشان داد Scheduler مشترک `npgb_update_flow_schedule_locked` برای `model_logic == 3` در هر دو جهت، L3 residual-sigma را اعمال می‌کند. Scheduler اختصاصی `npgb_update_flow_schedule_l2_locked` نیز شاخهٔ L3-sigma دارد، برای `model_logic == 2` empirical offset را اعمال می‌کند؛ سپس مسیر `WdnpGameBubbleOnPacketLogic2Post` برای Logic 2، `npgb_l2_apply_sigma_deadline` را جداگانه اجرا می‌کند. در مقابل، Tick Anchor فعلی هر سه مقدار `NextArrivalUs`، `EnsemblePredIntervalUs` و `EligibleDeadlineUs` را با Tick پایدار بازنویسی می‌کند. آزمایش T2 با انتقال/یکپارچه‌سازی Shiftها و تغییر Anchor، Replay سناریوی noisy مربوط به Logic 3 را بدتر کرد و CI آن آزمایش رد شد. تغییر آزمایشی بازگردانده شد. T2 تا اثبات ترتیب دقیق Shiftها و عدم حذف/تکرار آن‌ها در هر Selector و هر جهت BLOCKED می‌ماند. |
| T3 — Cache پس از Eviction | تکمیل‌شده؛ CI سبز | پس از Eviction، Cacheهای TX/RX و کمینهٔ کلی Deadline از Flowهای فعال دوباره محاسبه می‌شوند. تست Production-linked پنجرهٔ Probe را پر می‌کند، Flow خارج از پنجره را نگه می‌دارد و هر سه Cache را بعد از Eviction بررسی می‌کند. |
| T4 — آموزش کل Stream | تکمیل‌شده؛ همراه T5 اعتبارسنجی شد | آموزش از تمام Startهای Stream، شمارش Blockهای ۱۰ثانیه‌ای، دو Pass با SQLite موقت و Prune پس از شمارش کامل؛ سقف 4096 برای هر جهت و Parent closure. تست 60s، High-cardinality، Tie/Depth و Merge سبز هستند. |
| T5 — GBPM v6 و Suffix Link | تکمیل‌شده در validation branch؛ CI سبز | v6 با سه فیلد جدید؛ Loader v4/v5 با SuffixLink=0؛ Backup پیش از Atomic Publish؛ Suffix fallback؛ Cooldown سی‌ودو Packet؛ برابری Bucketهای C/Python. تست‌های C و Python سبز هستند. |

### جزئیات T1

- تغییر فقط در مسیرهای ثبت خطا/کالیبراسیون انجام شد؛ فرمول پیش‌بینی و زمان‌بندی Logic 0/1/2/3 تغییر داده نشد.
- تست قابل‌حمل: `--self-test-idle-gap-error-guard`.
- نتیجهٔ CI در کامیت `817c201`: سبز.
- Build کامل MSVC x64 و اجرای Runtime واقعی روی Windows همچنان `LOCAL-VERIFY` است.

### یافتهٔ مهم برای T2

- در کد فعلی `dll/np/windivert_np_gamebubble.c`، تابع `npgb_update_flow_schedule_locked` بلوک L3 residual-sigma را برای TX و RX و فقط در `model_logic == 3` اجرا می‌کند.
- در `windivert_np_gamebubble_logic2.inc`، تابع `npgb_update_flow_schedule_l2_locked` بلوک L3 residual-sigma را برای مسیر Logic 3 نیز دارد؛ برای Logic 2، empirical offset وابسته به `WDNP_GB_L2_DISABLE_N5_EMPIRICAL_QUANTILE` را اعمال می‌کند. پس از آن، `WdnpGameBubbleOnPacketLogic2Post` برای Logic 2، `npgb_l2_apply_sigma_deadline` را اجرا می‌کند که Sigma جداگانهٔ L2 و ماسک `WDNP_GB_L2_DISABLE_SIGMA_DEADLINE_SHIFT` را بررسی می‌کند.
- بنابراین وجود L3-sigma در Scheduler مشترک قطعی است؛ عبارت قبلی Work Order که آن را انکار می‌کرد اشتباه بود و با این اصلاح جایگزین شد. وجود بلوک‌های مشابه در Scheduler اختصاصی L2 به‌تنهایی مجوز حذف یا ادغام آن‌ها نیست؛ مسیر فراخوانی و selector باید بررسی شود تا هیچ Shift دوبار اعمال یا حذف نشود.
- Tick Anchor فعلی در هر جهت `NextArrivalUs`، `EnsemblePredIntervalUs` و `EligibleDeadlineUs` را بازنویسی می‌کند؛ در نتیجه می‌تواند Transform قبلی Deadline را پاک کند. اصلاح باید بدون تغییر Predictor/Ensemble و با حفظ دقیق Transformهای مجاز همان Selector انجام شود.
- آزمایش قبلی T2 در کامیت `cf97e47` در سناریوی noisy، MAE را از `1485.56` به `1487.44` تغییر داد و پوشش Logic 3 نیز در چند اجرای Replay افت کرد؛ Job قابل‌حمل `51788189465` به همین Safety Regression رد شد. همان CI، تست `check_gamebubble_logic2_isolation.py` را نیز به‌دلیل تغییر Scheduler مشترک فراتر از Hook مجاز Pattern Memory رد کرد. این دو شکست جدا ثبت می‌شوند؛ هیچ‌کدام با حذف Assertion یا تضعیف تست قابل قبول نیست. پس از بازگردانی T2، CI مبنای `2a9b810` برای Logic 3 و Pattern Memory سبز شد.
- تغییر آزمایشی T2 و تست موقت آن در کامیت بازگردانی حذف شده‌اند. وضعیت T2 عمداً BLOCKED است؛ هیچ ادعای قبولی برای آن وجود ندارد.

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
## ثبت اجرای T6 — وضعیت پیاده‌سازی

**پیاده‌سازی انجام شده؛ CI آخرین HEAD هنوز در حال اجراست.**

- دوخوشه‌ای: `_distribution_summary` روی `log(gap)` با Weighted SSE، حداقل سهم ۲۵٪ برای هر خوشه و فاصلهٔ مرکز هندسی بیش از ۳۰٪ split را انتخاب می‌کند. Quantileهای خوشهٔ بزرگ‌تر در P10/P50/P90 و مرکز/سهم خوشهٔ دوم در Mode2Us/Mode2Permille ذخیره می‌شود؛ Stability هر دو خوشه باید برقرار باشد. در تساوی سهم، انتخاب Primary قطعی و به نفع خوشهٔ gap پایین‌تر است.
- Decay: Merge پیش‌فرض ۹۰۰/۱۰۰۰ دارد؛ Histogram قدیمی، Block support و Session support پیش از ادغام Scale می‌شوند و Bin/Nodeهای صفر حذف می‌شوند. تست Incremental برابر Full Rebuild را با decay=1000 می‌سنجد؛ تست مستقل decay=500 و decay=0 را بررسی می‌کند.
- Drop gate: هم `gbmem_rebuild.py` و هم خود `build_database` Session دارای Footer معتبر با نرخ Drop بیشتر از ۱٪ را رد می‌کنند. نرخ از `dropped / (complete + dropped)` محاسبه می‌شود؛ ۱٪ دقیق پذیرفته می‌شود. نام Session و دلیل عددی رد در stderr، خروجی status و فایل `.recovered.json` ثبت می‌شود؛ در صورت درخواست، Trace به Quarantine می‌رود.
- Idempotence: SHA256 هر Trace مصرف‌شده حفظ می‌شود؛ تکرار Trace فقط به‌عنوان duplicate گزارش می‌شود و DB دوباره Merge نمی‌شود. تست پنج Retry با نام‌های متفاوت ولی بایت یکسان، برابری کامل فایل، Node count و file size را بررسی می‌کند.
- Packetهای تکراری داخل یک Session حذف نمی‌شوند؛ فقط فایل Trace با SHA256 تکراری از چرخهٔ آموزش مجدد کنار گذاشته می‌شود.
- `PatternMemoryDecayPermille` اکنون در Config struct، Default=900، INI Load، Validator با بازهٔ `0..1000`، فایل‌های `PacketConfig/np_config.ini`، `np_config.ini` و `np_config I Using This Confige.ini` اضافه شده است. مقدار از `WindivertNpGameBubbleStart` به `WdnpGbMemoryStart` و سپس از Command Line ویندوز به `gbmem_rebuild.py --decay-permille` می‌رسد. تست C با مقدار 750 بررسی می‌کند که همین مقدار در Command ثبت شده؛ تست Python نیز CLI با مقدار 500 را اجرا می‌کند. مقدار 0 مجاز و به معنی حذف کامل پشتیبانی آماری قبلی است.
- Fixtureهای Prefix/Suffix و C Runtime با رفتار دوخوشه‌ای جدید سازگار شدند؛ تست‌ها برای عبور، Eligibility یا Loader را تضعیف نمی‌کنند. Rootهای چندقله‌ای ممکن است طبق قانون جدید Eligible شوند؛ Fixtureهای نیازمند Root غیر Eligible اکنون نسبت داده‌ای زیر ۲۵٪ برای خوشهٔ اقلیت دارند.
- تشخیص خطای Trainer ویندوز: مشخص شد Handle خروجی Builder با `CreateFileW(..., lpSecurityAttributes=NULL)` ساخته شده و به Child Process ارث نمی‌رسید؛ بنابراین حتی خطای Python در `gbmem-status.txt` خالی دیده می‌شد. اکنون Handle با `SetHandleInformation(..., HANDLE_FLAG_INHERIT, ...)` قابل‌ارث شده و خط فرمان واقعی Builder نیز برای عیب‌یابی ثبت می‌شود. این تغییر فقط مسیر تشخیص/لاگ Trainer است و روی Packet یا Predictor اثری ندارد.
- علت واقعی Fail در دومین Merge شناسایی شد: Decay مستقل هر Histogram bin با Floor می‌تواند مجموع Sampleهای باقی‌مانده را کمتر از Block/Session support decayed کند؛ Loader به‌درستی این GBPM را با `GBPM inconsistent node sample counts` رد می‌کرد. اکنون پس از Merge، Block support به `sample_count` و Session support به Block support محدود می‌شود. این Clamp فقط شواهد پشتیبانی را محافظه‌کارانه کم می‌کند؛ Sample یا Eligibility جعلی اضافه نمی‌کند و فرمول Predictor را تغییر نمی‌دهد. تست Decay نیز همین invariant را صریحاً بررسی می‌کند.
- در همان بازبینی روشن شد `training_session_count` شمارندهٔ هویت/تعداد Traceهای یکتای پردازش‌شده است، نه support آماری Node؛ بنابراین cumulative می‌ماند و با `processed_trace_hashes` هم‌خوان است. فقط Histogram، Block support و Session support هر Node decay می‌شوند. تست C که چهار Trace یکتا را پردازش می‌کند، مقدار ۴ را حفظ می‌کند.
- در CI مربوط به HEAD `51b3e65`، پس از اصلاح Merge، C Runtime از خطای قبلی عبور کرد؛ دو Fail باقی‌مانده فقط انتظار قدیمی تست‌های Python بود که `training_session_count` را پس از Merge برابر ۲ می‌خواستند. اکنون انتظار تست‌ها به تعداد Traceهای یکتای واقعی (۳) اصلاح شده است؛ HEAD جدید باید دوباره CI شود.

**اعتبارسنجی CI:** در HEAD `2fa88f8`، تست‌های Python/Pattern Memory و Inventory Gate سبز شدند؛ Windows Golden به‌علت Fixture قدیمی که Root را در دادهٔ دوخوشه‌ای Eligible می‌کرد Fail شد. Fixtureهای C Runtime در commit `ba9fb9a` اصلاح شدند. نتیجهٔ نهایی Workflowهای HEAD جدید باید قبل از بستن T6 خوانده شود. Build کامل DLL روی چیدمان محلی کاربر همچنان `LOCAL-VERIFY` است.

---

- دو قله: اگر دو خوشه Histogram لگاریتمی هرکدام ≥25% نمونه و فاصله مرکزها >30% بود: `P50/P10/P90` از خوشه بزرگ‌تر، `Mode2*` از دومی. Stability داخل هر خوشه سنجیده شود.
- فراموشی: هنگام Merge شمارش‌های قدیمی در `PatternMemoryDecayPermille` (پیش‌فرض 900) ضرب و صفرها حذف شوند.
- Session با Drop بیش از 1% آموزش داده نشود و دلیلش در status بیاید.
- نمونه تکراری داخل بازی حذف نشود.

تست: Merge پنج‌باره داده یکسان، تعداد Node و حجم فایل ثابت بماند.

## T7: Golden جدید

`run_gamebubble_logic2_isolation_golden.ps1` مبنای ثابت `c6ca4a9` دارد. بعد از T1 تا T6 اسکریپت `run_gamebubble_all_logic_golden.ps1` با مبنای کامیت T6 بساز. از اینجا به بعد، با همه کلیدهای جدید Off یا Shadow، تمام فیلدهای پیش‌بینی هر چهار Logic باید Bit-identical باشند.

## T8: زیرساخت کلیدها

برای N1 تا N6: `Tech<Name>InboundMode` و `Tech<Name>OutboundMode` با مقدار `0=Off, 1=Shadow, 2=Active`، پیش‌فرض 0 (`Name` = Kalman, Conformal, Hazard, Bocpd, FixedShare, Conditional). هر کلید در چهار جا: struct، پیش‌فرض، Load، Validator (بازه 0..2).

Bitهای L2 (0 تا 21 پر هستند): 22=N1، 23=N2، 24=N3، 25=N4، 26=N5، 27=N6، 28=Memory Expert. برای Logic 2 تکنیک فعال است مگر Bit خاموشی روشن باشد.

فایل جدید `include/np/windivert_np_gamebubble_tech.h`: توابع Pure و State هر تکنیک، جدا برای IN/OUT، داخل Flow. در Eviction و Reset جهت پاک شود.

قرارداد هر Expert: `publish()` قبل از Packet بعدی Forecast ثبت می‌کند؛ `score(actual)` هنگام رسیدن؛ سپس `update(actual)`. نمونه `idle_gap` امتیاز نمی‌گیرد.

## T9: N1 (IMM Kalman) و N6 (Conditional)

**N1:** سه فیلتر روی `[level, trend]`: Constant (`Qlevel=0.01R`, trend=0)، Trend (`Qtrend=0.001R`)، Noisy (`Qlevel=R`). `R` = EWMA مربع Innovation با alpha=0.05 و کف 100²µs². ماتریس انتقال: ماندن 0.95، هرکدام از بقیه 0.025. گام‌ها: Mixing، Predict، Update، احتمال Model با Likelihood گاوسی، Forecast = جمع وزنی. اگر همه Likelihood صفر شد، احتمال‌ها یکنواخت.
**N6:** جدول `[16 size bucket][5 position: 1,2,3-4,5-8,9+]`، در هر خانه EWMA interval (alpha=0.15) و تعداد. با کمتر از ۸ نمونه Forecast ندارد.

تست: ثابت، شیب‌دار، پرش Cadence، ورودی صفر و بسیار بزرگ؛ خروجی همیشه محدود به Min/Max کانفیگ و بدون NaN.

## T10: N2 (Conformal) و N3 (Hazard) — فقط Window و زمان Spin

**N2:** حلقه ۶۴ تایی `|actual-pred|`. `err = |actual-pred| > w`. `a += 0.01*(0.10 - err)`، محدود به [0.01,0.50]. `w = quantile(1-a)`، محدود به Min و Jitter Ceiling همان جهت. حداقل ۱۶ نمونه. محل اعمال: بعد از محاسبه `window` در دو تابع Schedule.
**N3:** حلقه ۶۴ تایی interval. زمان شروع Spin هرگز دیرتر از `LastArrival + q10` و پایان Spin حداکثر `LastArrival + q90`، در محدوده Lead و Miss timeout فعلی. حداقل ۳۲ نمونه. Deadline تغییر نکند.

مرتب‌سازی فقط آرایه ۶۴ تایی روی Stack.

## T11: N4 (BOCPD) و N5 (Fixed-Share) و Memory در Logic 2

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

در Logic 0/1/3 خروجی N1/N6 فقط وقتی جای `p` بنشیند که EWMA خطای آن در ۶۴ نمونه حداقل 5% کمتر از `p` فعلی باشد؛ برگشت وقتی دیگر بهتر نیست.

## T12: ترکیب نرم و Drift Guard (هر دو پیش‌فرض Off)

**ترکیب نرم** (`PatternMemoryBlendMode`، فقط Logic 0/1/3): در Active، فقط Deadline ترکیب شود:
`w = clamp((SampleCount - 8) / 24, 0, 1)` و `deadline = base + w * (mem - base)`.
اگر `base == 0` باشد، رفتار `PatternMemoryColdArm` فعلی اعمال شود. State مدل تغییر نکند. در Logic 2 ترکیب نکن؛ وزن Expert همین کار را می‌کند.

**Drift Guard** (`PatternMemoryDriftGuard`): جدا برای هر Flow و جهت، در ۱۶ پیش‌بینی امتیازدهی‌شده خطای Memory را با خطای پیش‌بینی پایه همان Packet مقایسه کن. اگر میانگین خطای Memory بیشتر بود، Memory برای ۲۵۶ Packet در آن Flow فقط Shadow شود و شمارنده‌اش در status بیاید. Node دیتابیس از Runtime تغییر نکند؛ فراموشی فقط کار Trainer است (T6).

تست: الگوی تغییرکرده باید Guard را فعال کند؛ الگوی ثابت نباید.

## T13: قبولی و تحویل

برای هر تکنیک × Logic × جهت، روی Sessionهای دیده‌نشده: Off در برابر Shadow (باید یکسان) و Active. شرط Active: MAE و p95 بدتر نشده و حداقل یکی بهتر؛ Hit کمتر و False Arm بیشتر نشده. در غیر این صورت پیش‌فرض Off بماند و عدد گزارش شود. برای L2 زمان پردازش p99 گزارش شود؛ اگر از Lead پیش‌بینی بیشتر است، رفع شود.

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
