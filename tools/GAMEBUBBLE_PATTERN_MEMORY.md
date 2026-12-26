# GameBubble Adaptive Traffic Pattern Memory

این زیرسیستم یک Prefix Trie مستقل از منطق‌های پیش‌بینی GameBubble است. هر چهار Logic 0/1/2/3 از همان دیتابیس استفاده می‌کنند، اما state زنده برای هر Flow و هر جهت جداست. این ماژول به‌صورت پیش‌فرض خاموش است و مدل‌های اصلی را بازنویسی نمی‌کند.

## اجزای پیاده‌سازی

- dll/np/windivert_np_gamebubble_memory.c و include/np/windivert_np_gamebubble_memory.h: بارگذاری امن GBPM، lookup محدود به ۸ بسته، P10/P50/P90، ارزیابی hit/miss و اعمال Deadline فقط در حالت Active.
- dll/np/windivert_np_gamebubble_memory_trainer.c و include/np/windivert_np_gamebubble_memory_trainer.h: آموزش افزایشی Native، ساخت Candidate، Merge و انتشار اتمیک GBPM v6 در Worker پس‌زمینه.
- tools/gbmem_format.py: فرمت نسخه‌دار GBPM، آموزش Trie، ذخیره اتمیک، CRC و اعتبارسنجی ساختار.
- tools/gbmem_rebuild.py: ساخت دیتابیس از Sessionهای مستقل.
- tools/gbmem_replay.py: Replay با جداسازی Train/Test و مقایسه با Deadline واقعی Logicها.
- tools/tests/test_gbmem_format.py، test_gbmem_rebuild.py و test_gbmem_replay.py: تست‌های فرمت، Session isolation، جهت‌ها، CRC، eligibility، fingerprint و Replay.
- Trace Capture یک sidecar CSV جداگانه برای Deadline واقعی Logic می‌نویسد؛ نوشتن فایل فقط در Writer thread کم‌اولویت انجام می‌شود.

## داده و حریم خصوصی

فایل Trace اصلی فقط این موارد را دارد: monotonic timestamp، اندازه‌ی بسته، جهت، پروتکل و Flow ID هش‌شده با Salt مخصوص همان Session. IP خام و Payload ذخیره نمی‌شود. Salt داخل Header صفر است و در حافظه می‌ماند.

برای هر فایل Trace، یک فایل هم‌نام با پسوند -baseline.csv ساخته می‌شود. این فایل فقط Session ID، Flow ID هش‌شده، جهت، Logic، Timestamp و Deadline پیش‌بینی‌شده‌ی Logic را نگه می‌دارد. هر دو فایل نام یکتا دارند و روی فایل قبلی نوشته نمی‌شوند.

- Ring هر Writer: 65536 رکورد.
- سقف هر فایل: 64 MiB.
- سقف پوشه: 512 MiB؛ فایل‌های قدیمی‌تر فقط پس از انتشار موفق دیتابیس حذف و در junk log ثبت می‌شوند.
- شمارنده‌ی dropped برای Trace و Baseline جداست و در Stats گزارش می‌شود.
- برای Replay و پذیرش T13، Session باید Footer معتبر و dropped=0 داشته باشد. Trainer دوره‌ای Native می‌تواند Trace تاریخیِ بدون Footer را بازیابی کند: فقط Recordهای کامل را می‌خواند و Tail ناقص را کنار می‌گذارد؛ فایل Writer فعال هرگز وارد آموزش نمی‌شود. Trace دارای Footer خراب یا نرخ Drop بالاتر از Gate همچنان رد می‌شود.

## تنظیمات

در بخش [GameBubble]:

    TrafficTraceEnabled=1
    TrafficTraceDirectory=

    PatternMemoryInboundMode=0
    PatternMemoryOutboundMode=0
    PatternMemoryColdArm=0
    PatternMemoryColdPackets=8
    PatternMemoryGapSplitUs=200000
    PatternMemoryMinBursts=5
    PatternMemoryMinSessions=2
    PatternMemoryMaxCvPermille=500
    PatternMemoryDatabasePath=

Modeها:
- 0: Off؛ هیچ lookup یا دخالت حافظه در آن جهت انجام نمی‌شود.
- 1: Shadow؛ lookup و امتیازدهی انجام می‌شود، Deadline Logic تغییر نمی‌کند.
- 2: Active؛ فقط Nodeهایی می‌توانند Deadline را override کنند که Replay برای همان جهت و Logic تأیید کرده و Active mask در دیتابیس دارند.

مسیر خالی دیتابیس یعنی:
%LOCALAPPDATA%\NP\GameBubble\traffic-memory.gbpm

اگر Thresholdهای داخل Header دیتابیس با تنظیمات Runtime برابر نباشند، دیتابیس fail-closed رد می‌شود. هنگام ساخت دیتابیس، پارامترهای CLI را با تنظیمات بالا هماهنگ نگه دارید.

## ساخت دیتابیس

ابتدا چند Session کامل و مستقل با Trace فعال ضبط کنید. برای eligibility پیش‌فرض حداقل ۵ Burst و حداقل ۲ Session مستقل لازم است.

    python tools/gbmem_dump.py --help
    python tools/gbmem_rebuild.py .\traces\session-01.bin .\traces\session-02.bin .\traces\session-03.bin --gap-split-us 200000 --min-bursts 5 --min-sessions 2 --max-cv-permille 500 --output "$env:LOCALAPPDATA\NP\GameBubble\traffic-memory.gbpm"

Builder الگوی هر Burst را بر اساس جهت و پروتکل می‌سازد؛ Root با bucket اندازه‌ی بسته‌ی اول و هر Child با ترکیب bucket فاصله‌ی زمانی و bucket اندازه‌ی همان بسته‌ی بعدی کلید می‌خورد. انتخاب Candidate اکنون با Space-Saving و سقف 4096 کاندید در هر جهت انجام می‌شود؛ Pass دوم Histogram و Support دقیق را فقط برای این مجموعه محاسبه می‌کند. در نتیجه، در مرز سقف ممکن است مجموعه با Top-K سراسری نسخهٔ قبلی تفاوت داشته باشد؛ Native و Python از الگوریتم و ترتیب Flow/Direction/Protocol یکسان استفاده می‌کنند. برابری روی داده‌های بزرگ باید با Differential و گزارش اختلاف اندازه‌گیری شود.

برای بازسازی از Raw Sample ذخیره‌شده در GBPM (بدون نیاز به Traceهای اصلی):

    python tools/gbmem_rebuild.py --from-database "$env:LOCALAPPDATA\\NP\\GameBubble\\traffic-memory.gbpm" --output "$env:LOCALAPPDATA\\NP\\GameBubble\\traffic-memory-rebuilt.gbpm"

این مسیر فقط Trie را از Raw Sample محدود داخل دیتابیس دوباره می‌سازد و Active maskها را پاک/غیرفعال نگه می‌دارد. برای Active promotion باید Traceهای اصلی Train، گزارش Replay و fingerprint دقیق آن‌ها در دسترس باشد؛ گزارش Promotion از مسیر --from-database پذیرفته نمی‌شود. فایل GBPM علاوه بر Trie، یک بخش Raw Sample محدود تا 8 MiB نگه می‌دارد. هر Raw Record دارای SessionIndex است تا Burstها و Sessionهای مستقل در بازسازی بعدی قابل تفکیک باشند؛ Traceهای کامل همچنان جداگانه حفظ می‌شوند. برای هر Prefix، P10/P50/P90 فاصله‌ی بعدی و تعداد Burst/Session مستقل ذخیره می‌شود. حداکثر 4096 Node برای هر جهت و حداکثر عمق ۸ بسته وجود دارد.

## محدودسازی حافظه و Cancellation در Trainer Native

در 2026-12-26 مسیر Build/Merge برای جلوگیری از رشد نامحدود حافظه محدود شد:

- Space-Saving Candidate pool برابر 65,536 برای هر جهت (16 برابر Top-K نهایی 4,096) است. پس از Pass دوم، SampleCount دقیق رتبه‌بندی می‌شود و حداکثر 4,096 Node برای هر جهت باقی می‌ماند.
- Candidateهای باقی‌مانده در Pass دوم دوباره روی Traceها پیمایش می‌شوند؛ SampleCount، Histogram، Burst و Session دقیق فقط برای همان مجموعه محاسبه می‌شوند. Parent closure از نگه‌داشتن Child بدون Parent جلوگیری می‌کند.
- Hash index از tombstone استفاده می‌کند، تعداد tombstoneها را محدود می‌کند و قبل از پرشدن Slotها Rebuild می‌شود؛ جایگزینی Candidate باعث حلقهٔ بی‌پایان یا اسکن نامحدود نمی‌شود.
- سقف ورودی Build برابر 1,500,000 رکورد برای کل Sessionها و سقف Histogram برابر 2,000,000 مقدار متمایز است. بیشتر از این سقف‌ها fail-closed رد می‌شود؛ Candidate/Database قبلی منتشر یا جایگزین نمی‌شود.
- Reader فایل GBTR را با Chunkهای 4096 رکوردی می‌خواند و بین Chunkها Cancellation را بررسی می‌کند. آرایهٔ رکوردهای مرتب‌شونده همچنان bounded است و ورودی از سقف کل رد می‌شود.
- Callback مربوط به stop/deadline در خواندن Chunkها، Merge Sort، حلقه‌های Build، Merge Trie، Histogram و پیمایش Rootها بررسی می‌شود. Trainer همان Event را به Core می‌دهد که برای Stop صریح و Deadline توسط Monitor علامت‌گذاری می‌شود.
- Trie در حافظه Childها را به‌صورت آرایهٔ Sparse و مرتب‌شدهٔ (edge,node) نگه می‌دارد؛ در GBPM v6 هنگام Save/Load به آرایهٔ ثابت 384تایی تبدیل می‌شود تا فرمت دیسک سازگار بماند.
- Python Builder همان ظرفیت Candidate، ترتیب Flow/Direction/Protocol، Parent closure و Exact Top-K نهایی را اجرا می‌کند.

**نتایج پذیرش در CI:**
- 3 فایل × 500,000 رکورد: peak_rss_kb=96668 (حدود 94.4 MiB)، 8,192 Node نهایی، 24,786 Histogram entry؛ کمتر از سقف 256 MiB.
- Cancellation در Build و Merge: هر دو elapsed_ms=0 در تست callback؛ زیر یک ثانیه.
- Fixture دارای 8,192 Node در Exact Top-K: exact=8192, online=8192, overlap=8192, missed=0, extra=0, precision=1.0000, recall=1.0000.
- C/Python differential برای Build و Merge و GBPM v6 codec/CRC round-trip سبز شدند؛ Native MSVC trainer compile نیز سبز شد.

محدودیت گزارش: برابری Exact Top-K روی Fixture بالا اندازه‌گیری شده است؛ این عدد ادعای ریاضی برای همهٔ توزیع‌های ممکن نیست. Logic 0/1/2/3، QoS، NP، مسیر Forward و محاسبات Predictorها در این تغییرات دست‌نخورده‌اند. Build کامل DLL روی درخت Local ویندوز در این CI انجام نشده است.

## Shadow و تولید Baseline

بعد از ساخت یک دیتابیس اولیه، Mode را روی Shadow بگذارید و با Trace فعال بازی کنید. هر Trace sidecar شامل Deadline واقعی Logic انتخاب‌شده در همان جهت است. برای ارزیابی هر چهار Logic، باید Sessionهای تستی داشته باشید که در آن‌ها Logic مربوط به همان جهت واقعاً فعال بوده باشد.

## Replay و مجوز Active

Train و Test باید Sessionهای کاملاً جدا باشند. گزارش Replay علاوه بر نام‌ها، SHA-256 محتوای هر Trace و ترتیب دقیق فایل‌های Train را ثبت می‌کند؛ Rebuild هنگام Promotion ترتیب و Hashها را دوباره کنترل می‌کند و گزارش مربوط به فایل‌های دیگر را رد می‌کند. برای هر Trace تست، sidecar متناظر را به Replay بدهید. Replay تعداد و شناسه‌ی Packetهای Trace را با Sidecar یک‌به‌یک تطبیق می‌دهد؛ ردیف تکراری، جاافتاده یا اضافه باعث رد کل Replay می‌شود:

    python tools/gbmem_replay.py --train .\traces\train-01.bin .\traces\train-02.bin --test .\traces\test-logic0.bin .\traces\test-logic1.bin --baseline-csv .\traces\test-logic0-baseline.csv .\traces\test-logic1-baseline.csv --report .\replay-report.json

Replay ابتدا Gate کلی هر جهت/Logic را بررسی می‌کند و سپس هر Prefix Node را جداگانه ارزیابی می‌کند. هیچ Nodeای صرفاً به‌خاطر بهتر بودن میانگین کل جهت فعال نمی‌شود. برای هر Node باید:
1. حداقل تعداد paired sample موجود باشد.
2. P50 و P95 خطای مطلق حافظه هر دو از Baseline واقعی بهتر باشند.
3. تعداد missها بیشتر نشود.
4. تعداد false-armها بیشتر نشود.

سپس دیتابیس را با دقیقاً همان Training Sessionها و با همان ترتیب ورودی Replay بسازید تا Active mask فقط روی Nodeهای تأییدشده قرار گیرد. اگر مجموعه یا ترتیب Training Sessionها تغییر کند، Replay را دوباره اجرا کنید:

    python tools/gbmem_rebuild.py .\traces\train-01.bin .\traces\train-02.bin --promotion-report .\replay-report.json --output "$env:LOCALAPPDATA\NP\GameBubble\traffic-memory.gbpm"

فقط بعد از این مرحله Mode مربوطه را به 2 تغییر دهید. Active بدون mask تأییدشده هیچ override انجام نمی‌دهد. ColdArm به‌طور پیش‌فرض خاموش است؛ اگر صریحاً روشن شود، فقط Logic 0/1/2 و فقط در موقعیت‌های اولیه‌ی Burst مجازند. Logic 3 هرگز ColdArm نمی‌شود.

## آموزش دوره‌ای Native و محدودیت مسیر Packet

Builder و Replay پایتون همچنان ابزارهای Offline برای Rebuild دستی، Promotion و پذیرش هستند؛ هیچ‌کدام از Packet path اجرا نمی‌شوند. علاوه بر آن‌ها، Runtime یک TrainingThread کم‌اولویت دارد که هر PatternMemoryTrainingIntervalSeconds (پیش‌فرض ۶۰۰ ثانیه) Capture را Rotate می‌کند: ابتدا Writer جدید را فعال می‌کند، مسیر فایل فعال را به Trainer می‌دهد، Capture قبلی را می‌بندد و سپس WdnpGbMemoryTrainerBuildCandidateEx را روی Traceهای بسته‌شده و آرشیوی اجرا می‌کند. در شروع نیز یک Pass اولیه انجام می‌شود.

Trainer Native:
- فقط فایل traffic-trace-*.bin را می‌خواند؛ فایل فعالِ Writer را با مسیر کامل و مقایسهٔ case-insensitive کنار می‌گذارد.
- Trace دارای Footer را با قواعد کامل اعتبارسنجی می‌کند. Trace بدون Footer (مثلاً پس از Crash) فقط تا آخرین GBTR Record کامل بازیابی می‌شود؛ بایت‌های ناقص انتهایی دور ریخته می‌شوند. این Recovery برای آموزش دوره‌ای است و معیار سخت‌گیرانهٔ Replay/T13 را تغییر نمی‌دهد.
- SHA-256 هر Trace مصرف‌شده را در GBPM نگه می‌دارد؛ اجرای دوباره روی Traceهای تکراری دیتابیس را دوباره Decay یا بازنویسی نمی‌کند.
- برای هر Candidate یک Manifest موقت از مسیر Traceهای واقعاً مصرف‌شده می‌سازد. فقط بعد از Publish موفق Manifest ادغام و BIN/CSV همان Traceها Retire می‌شوند؛ Trace فعال و Traceهای مصرف‌نشده دست‌نخورده می‌مانند. Manifest تجمعی می‌ماند تا اگر فایل تکراری دوباره ظاهر شد، بدون Decay مجدد شناسایی و پاک‌سازی شود.
- Candidate را با کد Native می‌سازد، CRC/ساختار آن را دوباره می‌خواند و فقط پس از اعتبارسنجی، با MoveFileExW منتشر می‌کند؛ سپس Snapshot Runtime با SRW lock کوتاه تعویض می‌شود.
- Quota پوشه در شروع Runtime و در همهٔ خروج‌های Trainer اجرا می‌شود؛ فقط Artifactهای مدیریت‌شدهٔ Trace/Baseline را از قدیمی‌ترین حذف می‌کند و هر حذف در junk log ثبت می‌شود. دیتابیس اصلی و فایل Candidate از فهرست حذف مستثنا هستند. در شکست آموزش، Candidate منتشر نمی‌شود؛ اگر پوشه از سقف 512 MiB عبور کرده باشد، Housekeeping می‌تواند قدیمی‌ترین Traceهای مدیریت‌شده را مستقل از نتیجهٔ آموزش Retire کند.

در هیچ مرحله‌ای File I/O، Allocation، انتظار یا آموزش Trie وارد مسیر Packet نمی‌شود. Logic 0/1/2/3، QoS، NP، مسیر Forward و محاسبات Predictorها تغییر نمی‌کنند. فایل خراب یا با Threshold متفاوت رد می‌شود و Snapshot سالم قبلی باقی می‌ماند.

این مستند، نحوه‌ی استفاده از ابزارها و Gateها را توضیح می‌دهد؛ PASS بودن Build ویندوز یا تست عملی CS2/Valorant را ادعا نمی‌کند.

## تأیید نهایی اجرای Native

در commit `3de3079de1fc78b04b6e3647d53294b04362c2ab`، Windows Pattern Memory workflow سبز شد: Goldenهای Logic 0/1/2/3 و T6، Python tests، Native MSVC runtime و offline GBPM wrapper همگی PASS شدند. Portable trainer workflow نیز هر دو Job را سبز کرد. Build کامل DLL به‌علت Local-only inventory در GitHub عمداً اجرا نمی‌شود.
