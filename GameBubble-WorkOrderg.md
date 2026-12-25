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

## وضعیت اجرا و گزارش پیشرفت — 2026-12-25

| بخش | وضعیت | مدرک |
|---|---|---|
| P0 — مسیرهای فایل و Build gate | تکمیل‌شده در سطح GitHub | مسیرهای GameBubble به `dll/np/` و هدرها به `include/np/` منتقل شده‌اند؛ تست Local-layout و Inventory در CI اجرا شده است. Build کامل DLL به‌علت ۳۶ فایل محلیِ خارج از Snapshot گیت‌هاب قابل تولید نیست و در `LOCAL-VERIFY` باقی می‌ماند. |
| T0 — Replay تولیدی GBTR | تکمیل‌شده | `tests/gamebubble_replay_all.c` از کد Production لینک می‌شود؛ ساعت مجازی، اجرای Tick و خروجی CSV اضافه شده‌اند. Replay دو بار برای هر Logic اجرا و Byte-identical بودن خروجی بررسی می‌شود. |
| T1 — Idle gap | تکمیل‌شده | ثبت Tail/Error/Jitter/Calibration نمونهٔ idle-gap از آمار خطا کنار گذاشته شد؛ شمارش Armed Hit/Miss دست‌نخورده است. تست ۳۰ Packet + وقفه ۲s + ۱۰ Packet در CI سبز شد. کامیت: `817c201`. |
| T2 — Anchor/Deadline shift | متوقف؛ نیازمند تطبیق سند با کد | بررسی واقعی نشان داد مسیر مشترک `npgb_update_flow_schedule_locked` در نسخهٔ مبنا اصلاً L3 sigma را اعمال نمی‌کند؛ L3 sigma و empirical offset در مسیر اختصاصی `npgb_update_flow_schedule_l2_locked` داخل `windivert_np_gamebubble_logic2.inc` هستند. انتقال آزمایشی آن‌ها به مسیر مشترک، Replay سناریوی noisy مربوط به Logic 3 را بدتر کرد و CI رد شد. تغییر آزمایشی T2 از شاخهٔ اصلی کاری بازگردانده شد؛ هیچ Regression پذیرفته نشده است. قبل از اجرای دوباره T2 باید محل واقعی اعمال Shift و دامنهٔ Selectorها در این سند دقیق شود. |

### جزئیات T1

- تغییر فقط در مسیرهای ثبت خطا/کالیبراسیون انجام شد؛ فرمول پیش‌بینی و زمان‌بندی Logic 0/1/2/3 تغییر داده نشد.
- تست قابل‌حمل: `--self-test-idle-gap-error-guard`.
- نتیجهٔ CI در کامیت `817c201`: سبز.
- Build کامل MSVC x64 و اجرای Runtime واقعی روی Windows همچنان `LOCAL-VERIFY` است.

### یافتهٔ مهم برای T2

- در مبنای `c6ca4a9`، جست‌وجوی واقعی `npgb_l3_shift_deadline_by_residual_sigma` نشان داد دو بلوک Logic 3 و Logic 2 در Scheduler اختصاصی فایل Logic 2 قرار دارند؛ همچنین `npgb_l2_apply_sigma_deadline` یک مسیر اختصاصی دیگر برای Logic 2 است.
- Scheduler مشترک فایل `windivert_np_gamebubble.c` در مبنای فعلی بلوک L3 sigma متناظر ندارد. بنابراین فرض اولیهٔ T2 دربارهٔ وجود Shift یکسان در هر دو Scheduler با کد واقعی منطبق نیست.
- آزمایش انتقال به تابع مشترک، خروجی noisy را تغییر داد؛ برای نمونه در Replay گزارش شد MAE از `1485.56` به `1487.44` رسید و پوشش نیز در چند حالت افت کرد. این تغییر طبق شرط عدم بدترشدن هیچ Logic قابل قبول نیست.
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

تغییر:

1. بخش L3 sigma (و در L2، sigma و empirical offset) از دو تابع Schedule به تابع مشترک `npgb_apply_deadline_shifts(gb,f,outbound,logic,base_us,gc)` منتقل شود. خروجی Schedule باید Bit-identical بماند.
2. Anchor فقط `EligibleDeadlineUs = npgb_apply_deadline_shifts(..., LastArrival + stable_tick)` را بنویسد و `NextArrivalUs/EnsemblePred` را دست نزند.

تست: Flow با Logic 3، `BurstCount=0`، Level=16667، Residual variance غیرصفر؛ بعد از Tick مقدار Eligible باید کمتر از `LastArrival+16667` بماند.
این Fix یادگیری همه Logicها را کمی عوض می‌کند. اگر Replay برای یک Logic بدتر شد، گزارش بده و Merge نکن.

## T3: Cache بعد از Eviction

محل: `npgb_find`. بعد از مقداردهی Slot، در شاخه `if (evicted)` کنار `npgb_recompute_rx_lead_error_locked` تابع `npgb_recompute_deadline_caches_locked(gb)` هم صدا زده شود.

تست: Probe window را پر کن؛ Flow خارج از Slot حذف‌شونده Deadline داشته باشد؛ بعد از Eviction، `EarliestNextArrivalUs` باید همان Deadline باشد.

## T4: آموزش Memory از کل Stream

مشکل فعلی در `gbmem_format.build_database`: هر Burst فقط از Packet اول آموزش داده می‌شود و در `depth >= MAX_DEPTH` با `break` تمام می‌شود. Eligibility هم `len(node.bursts) >= min_bursts` است؛ Stream پیوسته یک Burst است و تقریباً هرگز Eligible نمی‌شود.

تغییر:

```python
for start in range(len(rows)):
    node = root(direction, protocol, size_bucket(rows[start].size))
    for depth in range(1, MAX_DEPTH + 1):
        i = start + depth - 1
        if i + 1 >= len(rows): break
        gap = rows[i+1].ts - rows[i].ts
        block = (burst_id, (rows[i].ts - rows[0].ts) // 10_000_000)
        node.observe(gap, block, session_id)
        if depth == MAX_DEPTH: break
        node = node.child_or_create(edge(gap, rows[i+1].size))
```

- تقسیم Burst همان `gap_split_us` موجود (پیش‌فرض 200000µs) بماند. Builder و Runtime باید یک مقدار داشته باشند؛ عدد ثابت دیگری ننویس.
- `node.bursts` به معنی تعداد Blockهای ۱۰ ثانیه‌ای مستقل می‌شود.
- سقف Node هر جهت: اول کامل بساز، بعد کم‌نمونه‌ترین‌ها حذف شوند (در تساوی، عمیق‌ترها اول). Trie نباید Node یتیم داشته باشد.

تست: یک Flow پیوسته 60s با الگوی تکراری `[7800,7800,16000]`؛ باید Node Eligible داشته باشد و موقعیت‌های بعد از Packet هشتم هم در آمار باشند.

## T5: GBPM v6 با Suffix Link و بدون خاموشی دائمی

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

## T6: کیفیت داده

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
