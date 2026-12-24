# دستور کار: پیاده‌سازی Adaptive Traffic Pattern Memory برای هر چهار Logic در GameBubble

> **مهم:** بخش ۱۵ (طراحی دقیق بر اساس کد) در هر تعارض بر بخش‌های ۱ تا ۱۴ اولویت دارد.


## 1. هدف اصلی

در GameBubble یک زیرسیستم مستقل با نام موقت `Adaptive Traffic Pattern Memory` طراحی و پیاده‌سازی کن که بتواند الگوهای زمانی ترافیک شبکه را از روی Packetهای واقعی یاد بگیرد، آن‌ها را ذخیره کند، در اجراهای بعدی بازیابی کند و در اختیار هر چهار Logic (0، 1، 2 و 3) قرار دهد.

هدف این قابلیت این است که GameBubble برای تشخیص الگوهای تکرارشونده‌ی ترافیک OUT و IN مجبور نباشد در هر Burst یا هر اجرای برنامه مجدداً از صفر یاد بگیرد.

برای مثال، اگر یک الگوی معتبر Burst قبلاً شناسایی و اعتبارسنجی شده باشد، در Burst بعدی باید بتواند از همان نمونه‌های اولیه از دانش قبلی استفاده کند؛ نه اینکه ابتدا تعداد زیادی Packet جمع کند و بعد تازه الگو را تشخیص دهد.

این سیستم باید از ترافیک یاد بگیرد، نه از نام بازی یا اسلحه.

## 2. قانون اساسی: حافظه مشترک، منطق مستقل

هر چهار Logic باید بتوانند از یک Pattern Memory مشترک استفاده کنند:

- Logic 0
- Logic 1
- Logic 2
- Logic 3

اما استفاده از حافظه مشترک به معنی یکسان‌کردن الگوریتم‌های چهار Logic نیست.

قوانین غیرقابل‌مذاکره:

1. هیچ‌کدام از چهار Logic نباید حذف، ادغام یا جایگزین شوند.
2. رفتار فعلی هر چهار Logic باید تا زمانی که Pattern Memory اطلاعات معتبر و قابل‌استفاده ندارد، حفظ شود.
3. Pattern Memory نباید مستقیماً خروجی یک Logic را به Logic دیگر تحمیل کند.
4. هیچ Logic نباید تاریخچه یا مدل داخلی Logic دیگری را دست‌کاری کند.
5. هر Logic باید بتواند اطلاعات مشترک را بخواند، ولی تصمیم نهایی و نحوه‌ی استفاده از آن در اختیار همان Logic باقی بماند.
6. هیچ تغییر ناخواسته‌ای در Packet Forwarding، ترتیب Packetها، مسیر شبکه، QoS یا سایر قابلیت‌های NP مجاز نیست.

## 3. معماری موردنیاز

زیرسیستم باید از اجزای مستقل زیر تشکیل شود:

### A. Packet Observation Layer

وظیفه: جمع‌آوری اطلاعات زمانی از Packetهای واقعی.

اطلاعات قابل‌جمع‌آوری:

- Timestamp دریافت یا مشاهده‌ی Packet
- Inter-Packet Gap
- Packet Size
- Direction (OUT/IN)
- تغییرات فاصله‌ی زمانی
- توالی فاصله‌های زمانی
- Burst Entry و Burst Exit
- مدت‌زمان Burst
- تعداد نمونه‌های معتبر
- تغییرات ناگهانی الگوی زمانی
- کیفیت و اعتبار نمونه‌ها

نکات:

- زمان‌ها باید با ساعت monotonic و دقت مناسب ثبت شوند.
- تفاوت timestamp مربوط به مشاهده‌ی Packet با زمان واقعی تولید Packet در برنامه باید حفظ شود.
- هیچ فرضی مبنی بر اینکه هر Packet معادل یک Bullet یا یک رویداد بازی است، مجاز نیست.
- Packetهای تکراری، نمونه‌های نامعتبر و داده‌های مخدوش باید شناسایی شوند.
- اطلاعات لازم برای تشخیص جهت و نوع ترافیک باید بدون ایجاد وابستگی به محتوای حساس یا Payload غیرضروری جمع‌آوری شوند.
- Observation نباید باعث تأخیر محسوس در مسیر Packet شود.

### B. Pattern Analysis Engine

وظیفه: استخراج الگوهای زمانی از نمونه‌ها.

حداقل قابلیت‌ها:

1. تشخیص Burst و تغییر وضعیت ترافیک.
2. تخمین cadence و توزیع Inter-Packet Gap.
3. تشخیص الگوهای سریع، متوسط، کند و نامنظم.
4. تشخیص Burstهای تکرارشونده.
5. تشخیص تغییر cadence در میانه‌ی Burst.
6. تشخیص تفاوت میان Burst پایدار و Burst گذرا.
7. محاسبه‌ی Confidence برای هر Pattern.
8. تشخیص اینکه الگوی فعلی با یک Pattern قبلی مطابقت دارد یا خیر.

از یک میانگین ساده برای توصیف Pattern استفاده نکن.

حداقل باید اطلاعات توزیعی، پراکندگی، تغییرات زمانی و توالی نمونه‌ها در مدل Pattern لحاظ شوند؛ زیرا دو ترافیک ممکن است میانگین فاصله‌ی مشابه داشته باشند اما رفتار زمانی کاملاً متفاوتی داشته باشند.

### C. Pattern Database

وظیفه: نگهداری چندین Pattern معتبر، نه فقط آخرین Pattern.

هر رکورد باید تا حد امکان شامل موارد زیر باشد:

- Pattern ID
- Direction
- Timing Signature
- Inter-Packet Gap Distribution
- Burst Duration Distribution
- Entry Characteristics
- Exit Characteristics
- Sample Count
- Independent Observation Count
- Confidence
- Prediction Error History
- Last Validation Time
- Last Usage Time
- Success/Failure Statistics
- Version
- Validity State

قوانین:

- یک Pattern نباید با یک مشاهده‌ی اتفاقی ساخته و به‌عنوان الگوی معتبر ذخیره شود.
- چند Pattern مشابه باید امکان هم‌زیستی داشته باشند.
- Pattern جدید نباید بدون ارزیابی، Pattern معتبر قبلی را بازنویسی کند.
- Patternهای کم‌اعتبار نباید در تصمیم‌گیری حساس استفاده شوند.
- Patternهای منسوخ یا بی‌اعتبار باید قابل شناسایی و کنارگذاری باشند.
- ظرفیت حافظه باید محدود و مدیریت‌شده باشد.
- برای جلوگیری از رشد نامحدود دیتابیس، سیاست حذف یا ادغام Patternها باید بر اساس اعتبار و میزان استفاده تعریف شود.
- ادغام Patternها فقط زمانی مجاز است که شباهت آماری و سازگاری آن‌ها اثبات شده باشد.

### D. Pattern Matching Engine

وظیفه: مقایسه‌ی ترافیک جدید با Patternهای ذخیره‌شده.

در زمان شروع Burst:

1. نمونه‌های اولیه‌ی OUT یا IN جمع‌آوری شوند.
2. Signature اولیه ساخته شود.
3. Patternهای مرتبط جست‌وجو شوند.
4. نزدیک‌ترین Patternهای معتبر رتبه‌بندی شوند.
5. Confidence و میزان شباهت محاسبه شود.
6. در صورت کافی‌بودن اطمینان، Pattern به‌عنوان Prior برای پیش‌بینی فعلی ارائه شود.
7. در صورت نبود تطابق معتبر، الگوریتم فعلی بدون دخالت حافظه ادامه دهد.

استفاده از Pattern نباید نیازمند تشخیص نام بازی، اسلحه یا نوع خاصی از برنامه باشد.

### E. Learning and Validation Engine

وظیفه: یادگیری از داده‌های جدید و ارزیابی صحت Patternهای قبلی.

هر Pattern باید با داده‌های بعدی اعتبارسنجی شود.

موارد موردنیاز:

- بررسی خطای پیش‌بینی
- بررسی ثبات cadence
- بررسی صحت تشخیص Burst Entry
- بررسی صحت تشخیص Burst Exit
- بررسی تعداد نمونه‌های مستقل
- بررسی تکرارپذیری Pattern
- تشخیص تغییر رفتار ترافیک
- کاهش Confidence در صورت افزایش خطا
- افزایش Confidence فقط پس از اعتبارسنجی مستقل

اطلاعاتی که از یک Burst یاد گرفته شده‌اند نباید به‌عنوان حقیقت قطعی در Burst بعدی استفاده شوند.

اگر Pattern قبلی دیگر با ترافیک فعلی مطابقت ندارد، باید به‌سرعت Confidence آن کاهش یابد و از استفاده‌ی اشتباه جلوگیری شود.

## 4. سه سطح حافظه

معماری باید سه سطح حافظه داشته باشد:

### Short-Term Memory

برای اطلاعات Burst جاری و نمونه‌های اخیر.

- سرعت دسترسی بالا
- نگهداری موقت
- مناسب برای تشخیص تغییرات فوری
- بدون نیاز به نوشتن دائمی روی دیسک

### Session Memory

برای Patternهای یادگرفته‌شده در اجرای فعلی.

- اشتراک بین چهار Logic
- حفظ Patternهای معتبر در طول Session
- امکان به‌روزرسانی سریع
- جلوگیری از تکرار فرآیند یادگیری از ابتدا

### Persistent Pattern Database

برای استفاده در اجراهای بعدی.

- ذخیره‌ی Patternهای معتبر
- بارگذاری هنگام شروع GameBubble
- نسخه‌بندی ساختار داده
- اعتبارسنجی اطلاعات هنگام بارگذاری
- مدیریت خرابی فایل
- امکان بازیابی امن
- ذخیره‌سازی اتمیک برای جلوگیری از خراب‌شدن دیتابیس

از نوشتن مداوم هر Packet روی دیسک خودداری کن. اطلاعات باید ابتدا در حافظه جمع‌آوری و با سیاست مشخص و کنترل‌شده ذخیره شوند.

## 5. نحوه استفاده چهار Logic

یک API مشترک و مستقل طراحی کن.

API باید قابلیت‌های زیر را فراهم کند:

- دریافت Observation
- جست‌وجوی Pattern
- دریافت Confidence
- دریافت Timing Signature
- ثبت نتیجه‌ی پیش‌بینی
- گزارش موفقیت یا شکست Pattern
- درخواست به‌روزرسانی Pattern
- دریافت وضعیت اعتبار Pattern

قوانین اختصاصی:

### Logic 0

- باید بتواند Patternهای معتبر را بخواند.
- رفتار Reset-Based فعلی آن نباید تغییر کند.
- حافظه نباید مانع Reset یا سیاست فعلی آن شود.

### Logic 1

- باید بتواند از Patternهای معتبر استفاده کند.
- Continuity و رفتار فعلی آن باید حفظ شود.
- حافظه نباید تاریخچه‌ی داخلی Logic 1 را بازنویسی کند.

### Logic 2

- باید بتواند Patternهای Burst و cadence را برای پیش‌بینی خود استفاده کند.
- مسیر اختصاصی فعلی آن باید حفظ شود.
- نباید منطق داخلی Logic 2 با Logicهای دیگر جایگزین شود.

### Logic 3

- باید بتواند Patternهای معتبر را به‌عنوان اطلاعات کمکی دریافت کند.
- سیستم ارزیابی، Confidence، Incumbent و Gateهای فعلی Logic 3 باید حفظ شوند.
- Pattern Memory نباید باعث عبور از محدودیت‌های کیفیت یا Gateهای Logic 3 شود.

در هر چهار Logic، استفاده از Pattern باید اختیاری، قابل‌کنترل و Fail-Closed باشد.

## 6. مسئله‌ی مهم: تعداد نمونه و سرعت یادگیری

یکی از اهداف اصلی این پروژه کاهش زمان لازم برای شناخت الگو است.

فرضیه‌ی مورد بررسی:

ترافیک متراکم‌تر ممکن است در یک بازه‌ی زمانی مشخص نمونه‌های زمانی بیشتری ایجاد کند و در نتیجه امکان تخمین سریع‌تر Pattern را فراهم کند.

اما تعداد Packetها الزاماً برابر تعداد رویدادهای بازی نیست.

بنابراین:

- تعداد واقعی Observationهای معتبر باید اندازه‌گیری شود.
- تعداد نمونه‌ها باید از تعداد رویدادهای فرضی بازی مستقل باشد.
- کیفیت نمونه‌ها مهم‌تر از تعداد خام آن‌ها باشد.
- برای Patternهای پرتکرار، یادگیری تجمعی انجام شود.
- برای Patternهای جدید، Confidence پایین در نظر گرفته شود.
- استفاده از Pattern باید با حداقل شواهد معتبر امکان‌پذیر شود، نه صرفاً با رسیدن به تعداد ثابتی Packet.

هدف این است که اگر دانش قبلی کافی وجود دارد، GameBubble بتواند از ابتدای Burst جدید از آن بهره ببرد.

## 7. جداسازی OUT و IN

Patternهای OUT و IN باید به‌صورت مستقل شناسایی و نگهداری شوند.

هیچ فرضی مبنی بر یکسان‌بودن الگوی زمانی دو جهت مجاز نیست.

هر دو جهت باید بتوانند از معماری مشترک استفاده کنند، اما Signature و تاریخچه‌ی خودشان را داشته باشند.

همچنین در صورت نیاز، الگوهای مرتبط با شرایط متفاوت شبکه باید قابل تفکیک باشند.

## 8. Performance و Thread Safety

این زیرسیستم باید برای مسیر حساس شبکه مناسب باشد.

الزامات:

- هیچ I/O دیسکی در مسیر حساس Packet انجام نشود.
- عملیات سنگین تحلیل و ذخیره‌سازی از مسیر حساس جدا باشند.
- از Lock طولانی در مسیر Packet جلوگیری شود.
- از تخصیص حافظه‌ی غیرضروری در مسیر حساس خودداری شود.
- ساختارهای داده باید ظرفیت و رشد کنترل‌شده داشته باشند.
- Thread Safety بین چهار Logic تضمین شود.
- خواندن Pattern نباید باعث توقف یا انتظار طولانی شود.
- خطا در حافظه نباید Packet Forwarding را مختل کند.
- در صورت نبود حافظه یا خرابی دیتابیس، رفتار فعلی چهار Logic ادامه پیدا کند.

قبل از انتخاب ساختار داده یا الگوریتم هم‌زمانی، معماری و محدودیت‌های واقعی کد فعلی را بررسی کن.

## 9. Persistence و امنیت داده

Persistent Database باید:

- ساختار نسخه‌بندی‌شده داشته باشد.
- در برابر فایل ناقص یا خراب مقاوم باشد.
- در زمان ذخیره‌سازی از روش اتمیک استفاده کند.
- در صورت ناسازگاری Version، از بارگذاری ناامن جلوگیری کند.
- امکان پاک‌سازی یا بازسازی دیتابیس را داشته باشد.
- اطلاعات نامعتبر را وارد مدل فعال نکند.
- حجم مصرفی و تعداد Patternها را محدود کند.

داده‌های ذخیره‌شده نباید شامل اطلاعات غیرضروری Payload، اطلاعات شناسایی کاربر یا محتوای خصوصی برنامه‌ها باشند.

## 10. تنظیمات و Fail-Closed

قابلیت جدید باید با تنظیمات صریح و معتبر کنترل شود.

الزامات:

- مقدار پیش‌فرض باید رفتار فعلی چهار Logic را حفظ کند.
- در صورت غیرفعال‌بودن، هیچ اثر جانبی بر Logicها وجود نداشته باشد.
- Config نامعتبر نباید باعث فعال‌شدن ناخواسته قابلیت شود.
- نبود فایل دیتابیس نباید موجب ساخت Pattern جعلی شود.
- خرابی دیتابیس نباید باعث توقف GameBubble شود.
- تغییر تنظیمات باید بدون تغییر رفتار سایر قابلیت‌های NP مدیریت شود.

هر Config Key جدید باید مستند و دارای Validation دقیق باشد.

## 11. آزمایش‌های الزامی

قبل از تأیید، تست‌های زیر لازم هستند:

### A. Pattern Learning

- یادگیری Pattern از چند Burst مستقل
- یادگیری چند Pattern متفاوت
- جلوگیری از ثبت Pattern تصادفی
- تشخیص تغییر cadence
- تشخیص Burstهای نامنظم

### B. Pattern Reuse

- استفاده از Pattern در Burst بعدی
- استفاده از Pattern پس از Restart برنامه
- بازیابی Patternهای معتبر
- عدم استفاده از Pattern نامعتبر
- کاهش Confidence پس از افزایش خطا

### C. Four-Logic Integration

هر چهار Logic باید جداگانه تست شوند.

برای هر Logic:

- حالت Memory Disabled
- حالت Memory Enabled بدون Pattern معتبر
- حالت Memory Enabled با Pattern معتبر
- حالت Pattern اشتباه
- حالت تغییر ناگهانی cadence
- حالت خرابی دیتابیس

### D. Regression

رفتار فعلی Logic 0، 1، 2 و 3 باید در حالت Memory Disabled حفظ شود.

هیچ تغییری در عملکرد Logicهای قبلی نباید بدون مدرک و تست پذیرفته شود.

### E. Performance

- اندازه‌گیری هزینه‌ی Observation
- اندازه‌گیری هزینه‌ی Pattern Lookup
- اندازه‌گیری Memory Usage
- اندازه‌گیری CPU Usage
- اندازه‌گیری Lock Contention
- اندازه‌گیری تأثیر بر Packet Processing
- اندازه‌گیری زمان بارگذاری دیتابیس

### F. Real-Traffic Validation

با ترافیک واقعی، Patternهای شناسایی‌شده را بررسی کن.

در صورت دسترسی به داده‌های Valorant و اسلحه‌های مختلف، موارد زیر را مقایسه کن:

- تعداد Observation معتبر در هر Burst
- توزیع Inter-Packet Gap
- تعداد Burstهای مستقل
- زمان لازم برای تشخیص Pattern
- خطای پیش‌بینی قبل و بعد از استفاده از حافظه

هیچ‌وقت نتیجه‌ی تست Synthetic را به‌عنوان اثبات بهبود Hit Registration در بازی معرفی نکن.

## 12. معیارهای پذیرش

این پروژه فقط زمانی کامل است که:

1. هر چهار Logic از یک Pattern Memory مشترک استفاده کنند.
2. حافظه بتواند چند Pattern مستقل را نگهداری کند.
3. Patternهای معتبر در Burstهای بعدی قابل بازیابی باشند.
4. یادگیری مجدد غیرضروری کاهش یابد.
5. Pattern نامعتبر به پیش‌بینی تحمیل نشود.
6. تغییر cadence به‌درستی شناسایی شود.
7. Persistence بعد از Restart سالم باشد.
8. هیچ I/O دیسکی در مسیر حساس Packet وجود نداشته باشد.
9. رفتار فعلی هر چهار Logic در حالت Disabled حفظ شود.
10. Regression تست‌ها بدون خرابی اجرا شوند.
11. هیچ قابلیت موجود NP یا GameBubble حذف یا خاموش نشود.
12. گزارش عملکرد شامل داده‌ی خام و نتایج تفکیک‌شده برای OUT و IN باشد.

## 13. روش اجرای کار

کار را مرحله‌ای انجام بده:

**مرحله 1: ممیزی کد موجود**

- شاخه و Commit واقعی را مشخص کن.
- تمام مسیرهای Logic 0 تا 3 را پیدا کن.
- محل دریافت Timestamp و Packet Observation را بررسی کن.
- ساختارهای موجود برای History، Burst، Prediction و Persistence را شناسایی کن.
- قبل از تغییر، وابستگی‌ها و خطرهای Regression را مشخص کن.

**مرحله 2: طراحی معماری**

- ساختار داده
- API مشترک
- Threading Model
- Persistence Format
- Validation
- Fail-Closed
- محل اتصال به چهار Logic

را مستند کن.

**مرحله 3: پیاده‌سازی مستقل**

ابتدا Pattern Memory را مستقل از چهار Logic پیاده‌سازی و تست کن.

**مرحله 4: اتصال تدریجی**

اتصال را بدون تغییر رفتار پیش‌فرض انجام بده.

هر چهار Logic باید بتوانند Pattern را دریافت کنند، اما تصمیم‌گیری خودشان را حفظ کنند.

**مرحله 5: تست و Regression**

تمام تست‌های بخش 11 را اجرا کن.

**مرحله 6: گزارش و مستندسازی**

فایل Work Order/گزارش پروژه را با وضعیت هر مرحله به‌روزرسانی کن.

برای هر مرحله مشخص کن:

- چه چیزی انجام شد؟
- چه فایل‌هایی تغییر کردند؟
- چه تست‌هایی اجرا شدند؟
- چه تست‌هایی موفق یا ناموفق بودند؟
- چه مواردی باقی مانده‌اند؟

## 14. محدودیت‌های مطلق

- بدون بررسی کد، حدس نزن.
- برای بهبود Synthetic Benchmark، Generator را دست‌کاری نکن.
- Threshold تست‌ها را برای سبزشدن تغییر نده.
- تست‌های موجود را حذف یا تضعیف نکن.
- رفتار Logic 0 تا 3 را بدون دلیل و تست تغییر نده.
- قابلیت‌های موجود NP را حذف یا غیرفعال نکن.
- Packet Forwarding را برای پیاده‌سازی حافظه تغییر نده.
- هیچ نتیجه‌ی In-Game را بدون آزمایش واقعی ادعا نکن.
- هیچ Pattern را صرفاً به دلیل تعداد نمونه‌ی بالا معتبر اعلام نکن.
- هیچ Pattern را صرفاً به دلیل شباهت میانگین زمانی معتبر اعلام نکن.

## خروجی نهایی مورد انتظار

یک زیرسیستم مستقل، مشترک، قابل‌اعتماد و قابل‌گسترش با نام `Adaptive Traffic Pattern Memory` که هر چهار Logic بتوانند از آن استفاده کنند.

هدف نهایی این است که GameBubble دانش زمانی ترافیک را از اجراهای قبلی حفظ کند، در Burstهای بعدی سریع‌تر الگو را تشخیص دهد و بدون نیاز به یادگیری مجدد از صفر، پیش‌بینی دقیق‌تری انجام دهد؛ درحالی‌که رفتار مستقل و ویژگی‌های فعلی هر چهار Logic حفظ می‌شوند.

**اولویت اصلی: صحت تشخیص، عدم ایجاد Regression، کمترین سربار در مسیر Packet و استفاده‌ی امن از دانش ذخیره‌شده؛ نه صرفاً افزایش سرعت تشخیص به هر قیمت.**

---

## 15. طراحی دقیق بر اساس کد (اولویت بالاتر از بخش‌های قبل)

مبنا: شاخه `feat/np-gamebubble-full-coexistence`، کامیت `34d1dea`. شماره خط‌ها تقریبی است؛ قبل از تغییر دوباره پیدا کن.

### 15.1 واقعیت‌های کد فعلی
- حافظه فقط per-flow است (`Flows[512]`) و با eviction یا Restart از بین می‌رود. Persistence وجود ندارد.
- بعد از Idle Gap، مسیرهای Logic 0/1 مقدار `Samples` را صفر و مدل را با خود Gap بازنشانی می‌کنند. Logic 3 از قبل Warm Start دارد. **سود اصلی حافظه در چند Packet اول بعد از Gap یا Restart است.**
- `WdnpGameBubbleOnPacket`: انتخاب‌گر 0 به `Pre64641ad`، 1 و 3 به `Post64641ad`، و 2 به `OnPacketLogic2` می‌رود.
- Eligibility در `npgb_update_flow_schedule_locked` (فایل `.c`) و نسخه متناظر آن در `windivert_np_gamebubble_logic2.inc` تعیین می‌شود.
- کانفیگ فعلی کاربر: `IN=0`، `OUT=3`، `ConfidenceMinSamples=2`، `IdleResetMs=200`.

### 15.2 قانون عدم خرابی مسیر پیش‌بینی
1. حافظه **هرگز** این‌ها را نمی‌نویسد: `Level/Trend/Var`، مقدارهای `*PredIntervalUs`، `NextArrivalUs`، خطاها، Calibration، State مربوط به L2/L3 و `Samples`.
2. تنها خروجی مجاز `TxEligibleDeadlineUs` / `RxEligibleDeadlineUs` است، در انتهای دو تابع Schedule بالا. یادگیری Logicها بر `NextArrivalUs` مدل خودشان می‌ماند و آلوده نمی‌شود.
3. نتیجه Match هنگام ورود Packet در State جدا و مخصوص حافظه نوشته می‌شود؛ صدا زدن چندباره Schedule باید همان نتیجه را بدهد.
4. حالت‌ها: `PatternMemoryMode = 0 Off (پیش‌فرض) / 1 Shadow / 2 Active`، جدا برای IN و OUT. در Off هیچ کدی از حافظه روی Packet اثر ندارد. Shadow فقط پیش‌بینی حافظه را امتیاز می‌دهد.
5. Override در Active فقط وقتی مجاز است که همه برقرار باشند: Node واجد شرایط، `EnablePredictiveTimer`، فعال بودن همان جهت، `prediction_allowed`، و موقعیت در Burst حداکثر `MemColdPackets` (پیش‌فرض 8).
6. اگر مدل فعلی Eligible نیست: Logic 0/1/2 فقط با کلید جدا `PatternMemoryColdArm=1` می‌توانند از حافظه Deadline بگیرند. Logic 3 هرگز؛ Gateهای آن دور زده نمی‌شوند.
7. دو پیش‌بینی خطای پشت‌سرهم، حافظه را تا پایان همان Burst برای آن Flow خاموش می‌کند.
8. وقتی Override فعال است، Stable-Tick Anchor در `WdnpGameBubbleTick` نباید آن را بازنویسی کند. مسیر Anchor در حالت Off تغییر نمی‌کند.
9. Override روی Hit/Miss، Spin و Adaptive Window اثر می‌گذارد؛ این اثر باید جدا شمارش و گزارش شود.

### 15.3 دیتابیس بدون محاسبه Online
**جایگزین بخش‌های B و D:** هیچ تحلیل، مرتب‌سازی، میانه‌گیری یا جست‌وجوی خطی در مسیر Packet انجام نشود.

- ساختار: **Prefix Trie** از پیش ساخته‌شده، جدا برای هر Direction و Protocol.
- ریشه: ترکیب Direction، Protocol و سطل اندازه Packet اول. هر Child: ترکیب سطل لگاریتمی فاصله‌ی زمانی (۲۴ سطل ثابت) و سطل اندازه‌ی همان Packet بعدی (۱۶ سطل). عمق حداکثر 8 و حداکثر 4096 Node در هر جهت.
- هر Node از قبل دارد: `p10/p50/p90` فاصله بعدی، تعداد Burst مستقل، تعداد Session و پرچم `Eligible`.
- `Eligible` هنگام ساخت محاسبه می‌شود: حداقل 5 Burst، حداقل 2 Session، و `(p90-p10)/p50` زیر آستانه قابل تنظیم.
- هزینه هر Packet: یک تبدیل به سطل، یک اندیس آرایه و `Deadline = LastArrival + p50`.
- اگر فرزند نبود، فقط سطل‌های مجاور ±1 امتحان شوند و بعد Match متوقف شود. حدس ممنوع.
- Packet اول بعد از Gap باید بلافاصله از Node ریشه پیش‌بینی بگیرد (اگر Eligible است).

### 15.4 ثبت و ساخت در پس‌زمینه
- مسیر Packet فقط رکورد کوچک را در Ring Buffer از پیش تخصیص‌یافته می‌گذارد (زیر همان `gb->Lock`). Ring پر یعنی Drop و افزایش Counter.
- Thread کم‌اولویت: تقسیم Burst (`MemGapSplitUs`)، تجمیع و ساخت Trie جدید. تعویض نسخه فقط با جابه‌جایی Pointer زیر Lock کوتاه.
- ثبت `capture timestamp` یک‌بار برای هر Packet؛ مسیر دوم Core نباید نمونه تکراری بسازد.
- ذخیره: دوره‌ای و هنگام خاموش شدن؛ فایل موقت، CRC32، Magic و Version، سپس `MoveFileExW` با `REPLACE_EXISTING | WRITE_THROUGH`.
- IP در فایل ذخیره نشود.
- اگر مرز سطل‌ها یا Version عوض شد، فایل قدیمی رد شود.

### 15.5 داده ذخیره‌شده و Decode
- برای هر Packet فقط: فاصله (µs)، اندازه، جهت، Protocol. برای هر Burst: Gap قبلی، طول و شناسه Session.
- **Payload نه ذخیره شود و نه Decode.** پیش‌بینی زمانی به آن نیاز ندارد و محتوای بازی معمولاً رمز شده است.
- فایل دو بخش دارد: نمونه خام محدود (Ring، پیش‌فرض 8MB) و Trie کامپایل‌شده.
- ابزار Offline اضافه شود: `tools/gbmem_dump` برای Decode فایل به CSV، و `rebuild` برای ساخت دوباره Trie از نمونه خام.

### 15.6 ترتیب اجرا و دروازه‌ها
0. **اول اندازه‌گیری:** فقط ضبط Trace واقعی. گزارش تعداد Gapهای بزرگ‌تر از 20/50/200ms، تعداد Burst و توزیع فاصله‌ها برای IN و OUT. بازی‌های دارای Tick ثابت ممکن است تقریباً Gap نداشته باشند.
1. ساختار، Trie، فایل و Unit Testها، بدون اتصال به Logicها.
2. Replay آفلاین: مقایسه خطای موقعیت‌های 1 تا 8 با و بدون حافظه، برای هر Logic و جهت. داده آموزش و آزمون از Sessionهای جدا باشند.
3. Shadow روی ترافیک واقعی.
4. Active فقط برای جهت/Logicهایی که خطای p50 و p95 در Shadow بهتر شده و Miss و False Arm بدتر نشده است. در غیر این صورت همان Off بماند.

### 15.7 تست و تحویل
- Golden Test: در Mode 0 و 1، تمام فیلدهای پیش‌بینی و Deadline هر چهار Logic باید Bit-identical با کامیت مبنا باشند (گسترش `gamebubble_logic2_isolation_golden_probe.c`).
- تست فایل خراب، ناقص، Version اشتباه، Ring پر، eviction و تعویض Trie هم‌زمان با چند Worker.
- فایل‌های جدید: `np-c/windivert_np_gamebubble_memory.c/.h` و افزودن به `windivert.vcxproj`.
- Stats JSON: تعداد lookup، match، override، miss، fallback، drop و حجم دیتابیس، تفکیک IN/OUT و Logic.
- بعد از هر مرحله Build با MSVC و همه تست‌های موجود؛ گزارش تست اجرانشده را صریح بنویس.


## 16. گزارش پیشرفت اجرایی و وضعیت واقعی کار

**وضعیت کلی: بخش عمده‌ی زیرساخت Trace، Trie، Database، Replay و اتصال Shadow/Active پیاده‌سازی شده است؛ اما پذیرش نهایی هنوز انجام نشده و دو بخش طراحی اصلی (Session Memory/ساخت خودکار Trie در Runtime و نگهداری Raw Sample در خود دیتابیس) باقی مانده‌اند. Build ویندوز و تست واقعی هنوز اجرا نشده‌اند.**

### 16.1 پیاده‌سازی‌های موجود

#### A. Trace و Observation

- [x] Trace باینری نسخه 1 با Header برابر 32 بایت، Record برابر 20 بایت و Footer برابر 24 بایت.
- [x] Ring Buffer از پیش تخصیص‌یافته با ظرفیت 65536 رکورد و Writer کم‌اولویت مستقل.
- [x] ثبت monotonic QPC timestamp، Packet Size، Direction، Protocol و Flow ID هش‌شده با Salt مختص Session.
- [x] IP خام و Payload در Trace ذخیره نمی‌شوند؛ Salt داخل فایل صفر است و فقط در حافظه می‌ماند. Decoder و Builder نیز Header دارای Salt/Flags/Reserved غیرصفر یا Record دارای Reserved/فیلد نامعتبر را رد می‌کنند.
- [x] مسیر پیش‌فرض %LOCALAPPDATA%\NP\GameBubble، مسیر سفارشی و جلوگیری از overwrite.
- [x] سقف 64 MiB برای هر فایل و رزرو ظرفیت تا 128 MiB برای Trace و Baseline sidecar در سقف پوشه‌ی 256 MiB؛ فایل‌های قدیمی‌تر پاک می‌شوند.
- [x] کنترل duplicate/قدیمی‌بودن timestamp قبل از ثبت و جلوگیری از ثبت دوم از مسیر fallback بدون Timestamp.
- [x] Baseline sidecar با پسوند -baseline.csv اضافه شد. Writer مستقل و کم‌اولویت، Deadline واقعی Logic انتخاب‌شده را پس از پردازش Packet ثبت می‌کند؛ Flow ID همان Hash موجود در Trace است. اگر Scheduler برای آن Packet اجرا نشده باشد، Deadline فعلی Flow به‌عنوان Baseline ثبت می‌شود؛ اگر Memory Override فعال بوده، مقدار incumbent اصلی (حتی صفر) حفظ می‌شود.
- [x] Ring، سقف فایل، Footer، شمارنده‌ی Written/Dropped و Stats برای Baseline sidecar جداگانه وجود دارد.
- [x] Replay، Trace ناقص، Footer ناقص یا هر Trace دارای dropped record را برای آموزش/آزمون رد می‌کند؛ Baseline sidecar نیز باید دقیقاً یک ردیف برای هر Packet تست داشته باشد و هر ردیف تکراری/مفقود/اضافی رد می‌شود.

#### B. Trie و Runtime API

- [x] ماژول مستقل np-c/windivert_np_gamebubble_memory.c/.h و Header مشترک در include/np/.
- [x] هر چهار Logic از همان دیتابیس immutable استفاده می‌کنند؛ state زنده‌ی Pattern Memory برای هر Flow و هر جهت جداست.
- [x] Root با Direction، Protocol و Packet Size اول مشخص می‌شود.
- [x] هر Child با ترکیب Gap bucket و Packet Size همان Packet بعدی مشخص می‌شود؛ 24 Gap bucket × 16 Size bucket.
- [x] عمق حداکثر 8 Packet و حداکثر 4096 Node برای هر جهت.
- [x] P10/P50/P90، BurstCount، SessionCount، SampleCount و Eligibility در زمان Build محاسبه می‌شوند.
- [x] lookup در Runtime فقط index و چند دسترسی آرایه‌ای دارد؛ در صورت نبود Child فقط Gap bucket مجاور ±1 بررسی می‌شود.
- [x] اعتبارسنجی دیتابیس شامل Magic، Version، Header/Node size، CRC32، اندازه‌ی فایل، Root/Child bounds، ردکردن Child graph چرخه‌ای یا عقب‌رونده، جداسازی جهت‌ها، شمارنده‌ها و Flagهاست.
- [x] دیتابیس با Header شامل Thresholdهای آموزش ساخته می‌شود؛ Runtime در صورت اختلاف Thresholdهای Config و Header آن را Fail-Closed رد می‌کند.
- [x] Worker کم‌اولویت Runtime، تغییر اتمیک فایل GBPM را بررسی می‌کند؛ حتی اگر دیتابیس در شروع وجود نداشته باشد، حافظه در حالت خالی و بدون Override بالا می‌آید و اولین GBPM معتبر را Load می‌کند. نسخه‌ی جدید فقط پس از CRC/ساختار/Threshold validation با Snapshot قبلی Swap می‌شود. Flowهای دارای Generation قدیمی قبل از lookup از Root دوباره شروع می‌شوند؛ Tick نیز هنگام تغییر Mode از Active به Shadow/Off یا باقی‌ماندن Override از دیتابیس قبلی، ابتدا Deadline اصلی Logic را Restore می‌کند.
- [x] Runtime مسیر کامل و Resolve‌شده‌ی فایل GBPM را هنگام Load در Debug Output ثبت می‌کند.
- [x] مسیر C فقط Deadline واجد شرایط را در انتهای Schedule اعمال می‌کند؛ Level/Trend/Variance/Samples/NextArrival و state داخلی مدل‌ها توسط Memory نوشته نمی‌شوند.
- [x] Logic 2 از Schedule مستقل خودش استفاده می‌کند و ColdArm آن Gate مربوط به Gate-Bypass/Confidence را رعایت می‌کند.
- [x] state و overrideهای IN/OUT کاملاً جدا هستند.
- [x] دو Miss متوالی، استفاده از Memory را تا پایان همان Burst غیرفعال می‌کند.
- [x] Stable-Tick Anchor در جهتی که Memory واقعاً Deadline را Override کرده، آن Deadline را بازنویسی نمی‌کند.
- [x] Modeهای مستقل IN/OUT: Off=0، Shadow=1، Active=2؛ پیش‌فرض Off.
- [x] ColdArm پیش‌فرض خاموش است؛ فقط Logic 0/1/2 می‌توانند با مجوز Config و Gateهای لازم از آن استفاده کنند؛ Logic 3 هرگز ColdArm نمی‌شود. اعمال ColdArm در همان Schedule عادی هر Logic انجام می‌شود و مسیر Schedule دوم حذف شد تا مدل/Stats دوبار به‌روزرسانی نشوند.
- [x] Stats JSON شامل Lookup/Match/Override/Miss/Fallback/Disabled Burst، اندازه دیتابیس، Thresholdها و شمارنده‌های Trace/Baseline است.

#### C. ابزارهای Offline و Persistence

- [x] tools/gbmem_format.py: فرمت GBPM نسخه 4، Trie Builder، CRC32، ذخیره اتمیک و اعتبارسنجی کامل.
- [x] tools/gbmem_rebuild.py: ساخت دیتابیس از چند Trace مستقل، بازسازی مجدد از Raw Sample ذخیره‌شده در GBPM، و اعمال Active mask فقط با گزارش Replay منطبق بر fingerprint دقیق Traceهای Train.
- [x] tools/gbmem_replay.py: جداسازی Train/Test، دریافت Baseline CSV واقعی از sidecar، محاسبه‌ی خطای paired، Miss و False Arm.
- [x] Promotion در دو سطح Gate می‌شود: ابتدا جهت/Logic و سپس هر Prefix Node به‌صورت مستقل؛ بهتر بودن میانگین یک جهت باعث Active شدن خودکار همه‌ی Nodeها نمی‌شود.
- [x] Replay، Missهای Memory و Baseline را روی تمام پیش‌بینی‌های مستقل می‌شمارد؛ نمونه‌های بدون جفت Baseline نیز از Gate خطا/False-Arm حذف نمی‌شوند.
- [x] گزارش Replay، SHA-256 محتوای Traceهای Train/Test و ترتیب دقیق Train را ذخیره می‌کند؛ Rebuild هنگام Active promotion، Hash و ترتیب Train را دوباره کنترل می‌کند.
- [x] Active mask فقط روی Nodeهایی ذخیره می‌شود که Replay همان Node را تأیید کرده باشد.
- [x] Sessionهای Train و Test باید نام یکتا و کاملاً جدا داشته باشند؛ sidecar هر Test نیز باید کامل و بدون Drop باشد.
- [x] تست‌های Python برای Decode، CRC، Trace ناقص/Drop، جداسازی جهت، چند Session، eligibility، اندازه‌ی Packet در هر عمق Trie، Replay و رد/قبول Promotion بر اساس SHA-256 و ترتیب دقیق Train نوشته شده‌اند.
- [x] Workflow مستقل GitHub Actions برای اجرای تست‌های Python اضافه شد.

### 16.2 نتیجه‌ی اعتبارسنجی موجود

- [x] GitHub Actions برای Commit `c561408aa23c88b47e7f2918b56644f7263b8dd7` با موفقیت تمام شد؛ Run ID: `51616827063`؛ هر 17 تست Python موفق شدند. این Run فقط Trace/Trie/Database/Replay و ابزارهای Python را پوشش می‌دهد.
- [x] Compile مستقل MSVC برای Production GameBubble TU، Memory C module و Trace C module انجام شد؛ [ ] Build کامل `windivert.vcxproj` هنوز به فایل‌های Local-only نیاز دارد.
- [x] Compile/Link مستقل C برای Memory و Trace runtime tests با MSVC موفق شد؛ DNS Cache Bridge نیز Compile شد. [ ] Link کامل DLL و Warning audit کل پروژه هنوز باز است.
- [ ] Golden Bit-Identical برای تمام فیلدهای Logic 0/1/2/3 در Mode 0 و Shadow هنوز اجرا نشده است.
- [x] تست C مستقل Memory: 4 Worker، hot reload و رد دیتابیس خراب؛ Trace: Ring full در Primary/Baseline، resume و shutdown/footer اجرا شد. [ ] تست هم‌زمانی چند Worker در مسیر Packet و DLL کامل هنوز باز است.
- [ ] Capture واقعی CS2/Valorant، سنجش Drop و اندازه‌گیری هزینه‌ی CPU/Latency/Jitter هنوز انجام نشده است.
- [ ] اثر واقعی بر Hit Registration اثبات نشده است؛ هیچ ادعای In-Game ثبت نشده است.

### 16.3 فاصله‌های باقی‌مانده نسبت به طراحی کامل بخش 15

- [ ] آموزش خودکار Session و ساخت Trie از Ring درون Runtime هنوز اضافه نشده است. به‌جای آن، Trace Writer کم‌اولویت فایل خام را می‌سازد، Builder آفلاین Trie را تولید می‌کند و Worker Runtime نسخه‌ی جدید GBPM را به‌صورت اتمیک Hot-Reload می‌کند. این تصمیم عمداً مرتب‌سازی/quantile/build را از پردازش Packet خارج نگه می‌دارد؛ بنابراین بخش «ساخت Trie از Ring داخل Runtime» از متن اولیه‌ی 15.4 هنوز کامل نیست.
- [x] Raw Sample داخل GBPM: بخش Raw Sample با سقف 8 MiB کنار Compiled Trie ذخیره می‌شود؛ هر Record دارای SessionIndex است و Header، تعداد/اندازه‌ی Raw Recordها و CRC32 کل Payload اعتبارسنجی می‌شوند. ابزار Rebuild اکنون می‌تواند Trie را از همین Raw Sample بازسازی کند؛ Traceهای مستقل همچنان برای Replay و Active promotion دقیق حفظ می‌شوند.
- [ ] سیاست بازسازی/ادغام/حذف Patternهای قدیمی: ظرفیت Trie محدود است، اما سیاست بلندمدت ادغام یا حذف Pattern بر اساس Last Usage و Success/Failure هنوز وجود ندارد.
- [x] تست Runtime مستقل C برای Memory و Trace روی Windows/MSVC اجرا شد؛ [ ] Runtime کل DLL و مسیر واقعی Packet تا زمان Build کامل و اجرای محلی تأیید نشده است.

### 16.4 محدودیت‌های حفظ‌شده

- هیچ مسیر Compile/Include موجود در windivert.vcxproj تغییر داده نشده است؛ فقط ورودی C و Header جدید افزوده شده‌اند.
- هیچ تغییر عمدی در QoS، مسیر Forwarding، NP packet ownership، یا ریاضی پیش‌بینی Logic 0/1/2/3 انجام نشده است.
- Trace و Baseline فقط با Config صریح فعال می‌شوند؛ Pattern Memory در حالت پیش‌فرض Off است.
- Active بدون Active mask تولیدشده از Replay مستقل، Deadline را Override نمی‌کند.

### 16.5 ترتیب ادامه

1. در صورت حفظ الزام اولیه‌ی 15.4، تکمیل آموزش خودکار Session و Trie Builder در Runtime؛ در وضعیت فعلی آموزش آفلاین و Hot-Reload Runtime پیاده‌سازی شده‌اند؛
2. تکمیل تست‌های C و Golden Bit-Identical؛
3. Build واقعی MSVC در چیدمان Windows کاربر؛
4. Trace واقعی CS2/Valorant و بررسی Drop/Overhead؛
5. Shadow روی داده‌ی واقعی؛
6. Active فقط برای Prefix Nodeهایی که Replay مستقل تأیید کرده است.

**تا زمان عبور از این Gateها، نتیجه‌ی این کار «پیاده‌سازی کد و ابزارهای اصلی با اعتبارسنجی Python» است، نه تأیید نهایی عملکرد شبکه یا Hit Registration.**

### 16.7 تکمیل ایمنی ظرفیت Raw Sample

- [x] اصلاح شد: اگر تعداد Sessionهای ورودی از ظرفیت حداقلی Raw Sample در GBPM بیشتر باشد، Builder اکنون با خطای صریح متوقف می‌شود؛ دیگر انتهای آرایه را نگه نمی‌دارد و Sessionهای کامل قبلی را بی‌صدا حذف نمی‌کند.
- [x] وقتی ظرفیت محدود ولی کافی است، سهم Raw Sample به‌صورت مساوی بین Sessionهای ورودی تقسیم می‌شود و تست مستقل تضمین می‌کند هیچ Sessionای به‌علت برش انتهایی حذف نشود.
- [x] دو تست مرزی برای ظرفیت ناکافی و حفظ همه‌ی Sessionها اضافه شد.
- [x] این تغییر فقط در ابزار Offline دیتابیس و تست Python است؛ هیچ فایل C، مسیر Logic 0/1/2/3، Deadline، Config Runtime یا Packet path تغییر نکرده است.
- [x] GitHub Actions ویندوز و لینوکس اجرا شد؛ Golden مستقل و تست‌های Pattern Memory Python موفق شدند (Run `51629566354`).

### 16.8 افزودن دروازه‌ی Windows/MSVC به CI

- [x] Workflow مستقل GBPM اکنون علاوه بر تست‌های Python روی Ubuntu، یک Job جداگانه روی Windows runner دارد.
- [x] Job ویندوز MSVC Developer Environment را آماده می‌کند و اسکریپت Golden موجود را اجرا می‌کند؛ این اسکریپت خروجی تولیدی Logicهای 0/1/3 را با baseline پین‌شده به‌صورت Bit-Identical مقایسه می‌کند.
- [x] همان مجموعه تست‌های Python روی Windows نیز اجرا می‌شود تا اختلاف رفتار ابزارها/فایل‌ها بین سیستم‌عامل‌ها آشکار شود.
- [x] Checkout با تاریخچه کامل انجام می‌شود تا baseline commit موردنیاز Golden قابل دریافت باشد.
- [x] Job مستقل Golden/MSVC موفق شد؛ نتیجه‌ی جدید Run `51629566354` است.
- [x] Golden بیت‌به‌بیت selectorهای 0/1/3 را پوشش می‌دهد؛ Logic 2 نیز با Guard مستقل production-path در Run `51629546241` PASS شد. هنوز Golden بیت‌به‌بیت Logic 2 یا Build کامل DLL ویندوز ادعا نمی‌شود.
- [ ] Build کامل windivert.vcxproj در چیدمان واقعی کاربر و تست Runtime چند Worker همچنان باز است.

### 16.9 اصلاح مسیر Include در Golden Runner

- [x] اولین اجرای Windows CI ثابت کرد که MSVC و baseline worktree آماده می‌شوند، اما Compile شاخه‌ی جاری به‌علت نبودن مسیر `include/np` در آرگومان‌های `/I` متوقف شد؛ این خطا از Harness است و هنوز نتیجه‌ای درباره‌ی Golden یا Regression نمی‌دهد.
- [x] مسیر واقعی Header یعنی `include/np` به هر دو فرمان Compile (نسخه‌ی baseline و HEAD) اضافه شد؛ هیچ فایل تولیدی GameBubble یا منطق پیش‌بینی تغییر نکرد.
- [x] اجرای مجدد Golden ویندوز و Python ویندوز موفق شد؛ اختلاف اجرای تو‌در‌تو نیز با اصلاح CWD در Harness برطرف شد.

### 16.6 کامیت‌ها

- آخرین وضعیت تأییدشده‌ی تست‌های Python: Commit `d494fd0405085c6a077f65f2cd0dec061f41aa07`؛ 22/22 PASS؛ Run `51620644425`.
- این Run شامل ردکردن sidecar ناقص/تکراری، Trie چرخه‌ای با CRC معتبر، privacy-safe Trace header/record، Rebuild از Raw Sample، Replay miss accounting و fingerprintهای Session است. همچنان فقط Python را پوشش می‌دهد و C/MSVC را کامپایل نمی‌کند.
- هر تغییر بعدی در همین شاخه ثبت و در همین گزارش به‌روزرسانی می‌شود.

### 16.10 رفع خطاهای واقعی دروازه‌ی Windows و اصلاح تست Timestamp

- [x] CI نشان داد Golden برای baseline و HEAD هر دو فایل اصلی GameBubble را Compile می‌کند، اما نسخه‌ی HEAD هنگام Link به ۱۲ نماد از Trace و Pattern Memory نیاز دارد. Runner اکنون فایل‌های مستقل `windivert_np_gamebubble_memory.c` و `windivert_np_gamebubble_trace.c` را فقط در revisionهایی که وجود دارند Compile و Link می‌کند؛ baseline قدیمی بدون این فایل‌ها همچنان قابل ساخت می‌ماند.
- [x] شکست تست Capture Timestamp ریشه‌یابی شد: کد Header را با مسیر واقعی `windivert_np_tcp_rtt.h` از Include Directory پروژه وارد می‌کند، اما Guard قدیمی وجود مسیر نسبی `../include/np/...` را الزام می‌کرد. فقط شرط مسیر در تست با Include واقعی هم‌راستا شد؛ هیچ RTT یا منطق GameBubble تغییر نکرد.
- [x] Syntax-only ویندوز ۱۰۹ واحد از ۱۱۸ واحد را Compile کرد و ۸ واحد را به‌درستی به‌عنوان وابسته به Headerهای Local-only علامت زد. تنها واحد واقعاً Failed، `windivert_np_gamebubble_trace.c` بود: این فایل `windows.h` را قبل از Headerهای Winsock وارد می‌کرد. ترتیب Include به `winsock2.h` سپس `windows.h` اصلاح شد؛ تغییر فقط ترتیب Header است و منطق Trace را تغییر نمی‌دهد.
- [x] تست‌های Python روی Windows در Run قبلی موفق شدند؛ تست‌های Python روی Linux نیز در اجرای قبلی 22/22 موفق گزارش شده بودند.
- [x] Golden روی Windows/MSVC موفق شد: Run `51623187559`، Job `159563848474`؛ مقایسه‌ی تولیدی Logicهای 0/1/3 در TX/RX و چهار Trace با Baseline بیت‌به‌بیت یکسان بود.
- [x] همان Job تست‌های Python ویندوز را با نتیجه‌ی `24/24` موفق اجرا کرد.
- [x] Syntax-only روی Run `51623480909` / Job `159564847507` موفق شد: `110/118` واحد Compile شدند و ۸ واحد وابسته به Headerهای Local-only فقط گزارش شدند؛ Trace نیز PASS شد.
- [x] در همان Run، GCC Logic 3 و DNS cache bridge compile موفق شدند.
- [x] شکست Golden تو‌در‌تو ریشه‌یابی و رفع شد: Probe از CWD شاخه‌ی HEAD Header می‌گرفت؛ اجرای آن از Worktree انتخاب‌شده مشکل را برطرف کرد. Build کامل DLL همچنان به فایل‌های Local-only نیاز دارد.
- [x] Logic 2 production-path isolation guard PASS شد. [ ] Golden بیت‌به‌بیت Logic 2، Build کامل DLL با فایل‌های Local-only، تست چند Worker/Ring-full و تست واقعی CS2/Valorant همچنان باز هستند.

### 16.11 اصلاح Probe لینک تولیدی در Idle/Reseed

- [x] لاگ Run `51623179258` نشان داد Probe مستقل داخل `run_gamebubble_idle_reseed_tests.ps1` فقط `windivert_np_gamebubble.c` و Probe را Link می‌کرد؛ ۱۲ نماد تعریف‌شده در فایل‌های مستقل Memory و Trace به همین دلیل unresolved می‌ماندند.
- [x] اسکریپت اکنون فایل‌های `windivert_np_gamebubble_memory.c` و `windivert_np_gamebubble_trace.c` را در صورت وجود Compile و به Link اضافه می‌کند؛ مسیر `include/np` نیز به فرمان‌های Compile افزوده شد. این تغییر فقط Harness تست است و هیچ Stub برای توابع تولیدی اضافه نمی‌کند.
- [x] در Run `51623480909`، تست‌های Idle/Reseed، Logic 3 replay/quality، Config Loader و Probe لینک تولیدی GameBubble از مراحل اولیه عبور کردند؛ شکست فقط هنگام اجرای Golden تو‌در‌تو در Baseline رخ داد.
- [x] ترتیب Winsock در Trace اصلاح شد و Syntax-only بعدی PASS شد؛ در آخرین Run تعداد 110/118 واحد Compile شدند و 8 واحد Local-only قابل تأیید نبودند.

### 16.12 بررسی اختلاف Golden مستقل و Golden تو‌در‌تو

- [x] Job مستقل Golden روی همان نسخه‌ی کد موفق است (Run `51623480886`، Job `159564846817`): Logicهای 0/1/3 بیت‌به‌بیت برابر و Python ویندوز 24/24.
- [x] در Workflow کامل Regression، تست‌های قبلی Idle/Reseed، Config Loader و Logic 3 replay/quality موفق شدند؛ اجرای Golden داخل همان PowerShell step در Baseline با Exit Code 1 شکست خورد. بنابراین این شکست را Regression ریاضی تلقی نمی‌کنیم؛ علت هنوز مشخص نیست.
- [x] اسکریپت Golden اکنون هنگام Runtime failure، خروجی stdout Probe را هم در CI چاپ می‌کند تا علت دقیق `baseline golden probe runtime failed: 1` قابل مشاهده شود. این فقط Diagnostic در Harness است.
- [x] Regression کامل پس از رفع مسیر Include اجرا شد؛ Golden مستقل و تو‌در‌تو موفق شدند.

### 16.13 ریشه‌یابی Missing Flow در Baseline Golden

- [x] Diagnostic stdout ثابت کرد خطای Baseline Golden از Link نیست؛ Probe بعد از اولین Packet در selector 0 / OUT نتوانسته Flow را با Key ورودی پیدا کند.
- [x] Probe اکنون فقط در مسیر شکست، Count/ActiveCount، وضعیت Enabled و Hash کلید را چاپ می‌کند و برای Slotهای فعال، InUse، نتیجه‌ی KeyEqual، Family/Protocol/Ports و Hash را گزارش می‌دهد.
- [x] CI نشان داد Probe و Production Headerهای متفاوت می‌خواندند؛ پس از همسان‌کردن CWD، Flow در Golden ساخته شد و تست موفق شد.
- [x] `npgb_find`، ساخت Flow و مسیر Packet تغییر نکردند؛ مشکل فقط در Include resolution تست بود.

### 16.14 تشخیص مرحله‌ی Flow Creation

- [x] چون Diagnostic قبلی `Count=0 / ActiveCount=0` نشان داد Flow در Baseline ساخته نشده، شمارنده‌های فراخوانی Stubهای `WdnpKeyHash`، `WdnpKeyEqual` و `WdnpNowMs` به Probe اضافه شدند.
- [x] این شمارنده‌ها فقط در فایل تست هستند؛ کد تولیدی و مسیر Packet تغییر نکرده‌اند.
- [x] شمارنده‌ها نشان دادند Production TU به‌علت Header اشتباه، Config را با layout متفاوت می‌خواند؛ پس از اصلاح Harness، Golden تو‌در‌تو PASS شد.

### 16.15 هم‌ترازکردن Headerهای Probe با Translation Unit تولیدی

- [x] Counterها در Baseline نشان دادند `WdnpKeyHash` یک‌بار فراخوانی می‌شود، اما `WdnpKeyEqual` و `WdnpNowMs` فراخوانی نمی‌شوند؛ Flow در `npgb_find` پیش از ثبت Slot متوقف می‌شود، در حالی که Probe مقدار `ActiveCount=0` می‌بیند.
- [x] مقایسه‌ی Includeهای Translation Unit تولیدی و Probe یک تفاوت قطعی نشان داد: تولیدی قبل از تعریف ساختارهای GameBubble، `mmsystem.h` را وارد می‌کند ولی Probe وارد نمی‌کرد. Probe اکنون همان Header را با همان ترتیب Windows SDK وارد می‌کند تا layout و محیط ترجمه یکسان باشند.
- [x] فرضیه‌ی صرفِ `mmsystem.h` علت نبود؛ ریشه‌ی قطعی، Resolve شدن Header از CWD شاخه‌ی HEAD بود و با اجرای Probe از Worktree درست رفع شد.

### 16.16 تفکیک شکست Golden از تست‌های واقعی GameBubble

- [x] لاگ Run `51624916882` نشان داد تست اولیه‌ی Idle/Reseed موفق شد؛ Compile و Link واحد تولیدی GameBubble همراه Memory و Trace نیز موفق بود.
- [x] در همان Run، Differential تولیدی در حالت‌های ثبت‌شده‌ی all-on، bayesian، phase-pll، long-timescale، robust-mad، best-of، adaptive-model-selection، lag-pattern، AR2، stable-tick، prediction-calibration، change-point و recovery برای چهار Trace و TX/RX بیت‌به‌بیت PASS شد؛ تست‌های مستقل Logic 2 نیز تا مرحله‌ی گزارش هزینه/Replay و سناریوهای ثبت‌شده PASS شدند.
- [x] شکست نهایی از Golden تو‌در‌توی Baseline بود؛ پیام واقعی: `FAIL missing-flow selector=0 direction=0 trace=idle-gaps packet=0 count=0 active=0`. این شکست پیش از تولید Flow در Probe است و به‌تنهایی نشانه‌ی اختلاف خروجی پیش‌بینی نیست.
- [x] بررسی سورس نشان داد Baseline و HEAD از نظر محل ورود به `WdnpGameBubbleOnPacket` و guardهای Pre مسیر مشابه دارند؛ تغییر کد تولیدی برای رفع این تست مجاز نیست.
- [x] Probe تستی اکنون برای هر فراخوانی، selector واقعی config، جهت، protocol، flags و delta شمارنده‌های Hash/Equal/NowMs را جداگانه چاپ می‌کند تا نقطه‌ی خروج دقیق مشخص شود.
- [x] Run `51625829498` نشان داد ورودی‌های Probe معتبرند؛ Diagnostic داخل TU در Runهای بعدی علت Include mismatch را ثابت کرد.

### 16.17 نتیجه‌ی Diagnostic per-call و آخرین CI

- [x] Run `51625829498` / Job مستقل Golden `159572714246` موفق شد؛ Golden مستقل Logicهای 0/1/3 و Python ویندوز هر دو PASS شدند.
- [x] در همان Run، GCC Logic 3، DNS Cache Bridge و Local-layout staging validation موفق شدند.
- [x] Diagnostic per-call در Baseline این مقادیر واقعی را ثبت کرد: `selector_arg=0`، `actual_selector=0`، `dir=0`، `protocol=17`، `enabled=1`، `out=1`، `in=1` و `now_us=1000000`؛ بااین‌حال پس از فراخوانی `WdnpGameBubbleOnPacket`، delta هر سه شمارنده‌ی Hash/Equal/NowMs صفر بود.
- [x] بنابراین مسئله فقط «جست‌وجوی Flow» نیست؛ در اجرای Baseline مسیر از فراخوانی عمومی به مرحله‌ی `npgb_find` نمی‌رسد. دلیل دقیق داخل Translation Unit هنوز ثابت نشده است.
- [x] اختلاف layout به Header اشتباه در Probe نسبت داده شد؛ هیچ تغییر الگوریتمی یا Packet-path برای رفع آن انجام نشد.
- [x] Golden تو‌در‌توی Baseline در Run `51628194930` موفق شد؛ Syntax-only نهایی 110/118 واحد را Compile کرد و 8 واحد Local-only را نتوانست تأیید کند. Build کامل DLL به‌دلیل Inventory ناقص SKIP شد.

### 16.18 Instrumentation داخل Translation Unit موقت (فقط Golden Harness)

- [x] شمارنده‌های Probe بیرونی ثابت کردند آرگومان‌های قابل مشاهده در تست معتبرند، اما برای تفکیک قطعی guardهای داخلی کافی نیستند.
- [x] Golden Harness اکنون هنگام ساخت هر Baseline/HEAD، یک کپی موقت از `windivert_np_gamebubble.c` در همان پوشه‌ی `np-c` می‌سازد؛ فقط به کپی موقت، نقاط Diagnostic مرحله‌ای 1 تا 6 اضافه می‌شود (ورود عمومی، guard اولیه، guard جهت، ورود Lock و قبل از Flow-create).
- [x] کپی موقت پس از Compile در `finally` حذف می‌شود. فایل تولیدی اصلی، هدرها، منطق پیش‌بینی و مسیر Packet تغییر نمی‌کنند؛ Diagnosticها به stderr می‌روند تا CSV Golden آلوده نشود.
- [x] مراحل Diagnostic در Runهای بعدی اجرا شدند و نشان دادند مسیر Include اشتباه بود؛ کپی موقت Diagnostic پس از Compile حذف می‌شود.

### 16.19 اصلاح Diagnostic Harness قبل از اجرای مجدد

- [x] اولین اجرای Diagnostic موقت در Run `51626581914` قبل از Compile متوقف شد؛ anchor مربوط به selector در Baseline دو match داشت، چون یک selector دیگر نیز در همان فایل وجود دارد.
- [x] جست‌وجوی selector اکنون از ابتدای تابع عمومی `WdnpGameBubbleOnPacket` محدود می‌شود و فقط اولین match در همان ناحیه را instrument می‌کند.
- [x] تشخیص guard جهت با Regex مستقل از CRLF/LF انجام می‌شود؛ anchorهای Pre guard، Lock و Flow-create در هر دو فایل Baseline و HEAD بررسی شدند و موجودند.
- [x] Diagnostic Harness پس از محدودکردن anchor و line-ending مستقل، در Golden مستقل و Regression کامل اجرا شد.

### 16.20 اختلاف مقادیر ساختار در دو Translation Unit تأیید شد

- [x] Diagnostic مرحله‌ی 1 در Baseline ثابت کرد Production TU مقدار `model_logic=1000` و `GameBubble.Enabled=0` می‌خواند؛ Probe در همان لحظه `model_logic=0` و `Enabled=1` دارد.
- [x] `gb`، `Cfg`، `key` و `rtt_key` در Production TU غیرNULL هستند؛ بنابراین failure از null pointer یا selector ورودی Probe نیست.
- [x] این اختلاف، مشکل ABI/layout بین Translation Unitها را ثابت می‌کند؛ هنوز مشخص نیست اختلاف از `WDNP_GAMEBUBBLE`، `WDNP_CONFIG`، ترتیب Include یا وضعیت packing ناشی شده باشد.
- [x] Diagnostic اکنون آدرس `Cfg`، `sizeof(WDNP_CONFIG)`، offset بخش GameBubble، offset فیلدهای Enabled/selector، اندازه‌ی `WDNP_CFG_GAME_BUBBLE` و offset/size ساختار GameBubble را از هر دو TU چاپ می‌کند.
- [x] مقایسه‌ی layout کامل شد؛ اختلاف 4240/4808 بایتی از Header متفاوت در دو TU ناشی بود، نه از تغییر Struct تولیدی. هیچ Struct تولیدی برای رفع تست دست‌کاری نشد.

### 16.21 مقایسه‌ی اندازه‌ی Structها در Baseline و Probe

- [x] Run `51627138330` در Baseline دو layout متفاوت گزارش کرد: Production TU `sizeof(WDNP_CONFIG)=4240`، offset بخش GameBubble برابر 3104 و `sizeof(WDNP_CFG_GAME_BUBBLE)=1124`؛ Probe به‌ترتیب 4808، 3112 و 1684 گزارش کرد.
- [x] `sizeof(WDNP_GAMEBUBBLE)` نیز بین دو TU متفاوت بود (Production: 3,099,824؛ Probe: 7,257,376). این اختلاف، مشکل layout واقعی را تأیید می‌کند و دلیل مستقیم خواندن selector اشتباه است.
- [x] در Golden مستقل، هر دو TU layout یکسان داشتند (Config=4240، GameBubble offset=3104، GB config=1124، GameBubble object=3,099,824) و Golden موفق بود.
- [x] `/showIncludes` مسیر اشتباه را مشخص کرد؛ Probe به‌علت CWD شاخه‌ی HEAD Headerهای HEAD را می‌گرفت. اصلاح فقط در Harness اعمال شد.

### 16.22 ریشه‌یابی نهایی اختلاف ABI در Golden تو‌در‌تو

- [x] لاگ `/showIncludes` در Run `51627561892` ثابت کرد Production source از `baseline-worktree\np-c\windivert_np_config.h` استفاده می‌کند، اما Probe از `D:\a\np\np\np-c\windivert_np_config.h` (HEAD) استفاده می‌کرد.
- [x] به همین علت Production baseline با Config قدیمی (4240 بایت) و Probe با Config جدید HEAD (4808 بایت) کامپایل می‌شد؛ مقدار selector=1000 و Enabled=0 نتیجه‌ی مستقیم همین mismatch بود.
- [x] اسکریپت Golden اکنون مسیرهای Include را با `Join-Path $Root` برای هر Worktree می‌سازد و در لاگ چاپ می‌کند؛ این تغییر فقط Harness است.
- [x] Golden مستقل و تو‌در‌تو پس از اصلاح CWD هر دو PASS شدند؛ کد تولیدی برای رفع این مشکل تغییر نکرد.

### 16.23 جلوگیری از Shadow شدن Includeهای Baseline توسط Current Working Directory

- [x] Run `51627863385` نشان داد با وجود Include roots صریح Baseline، Probe هنوز Header را به‌صورت مسیر نسبی `np-c\windivert_np_gamebubble.h` از CWD شاخه‌ی HEAD Resolve می‌کرد؛ Production source به‌دلیل قرارداشتن در پوشه‌ی Baseline، Header درست را می‌گرفت.
- [x] کامپایل Probe اکنون در `Push-Location $Root` اجرا می‌شود و در `finally` به CWD قبلی بازمی‌گردد؛ آرگومان‌های Include صریح نیز حفظ شده‌اند.
- [x] مسیر CWD در CI چاپ می‌شود تا منبع Resolve شدن Header قابل مشاهده باشد.
- [x] Run `51628194930` ثابت کرد Golden تو‌در‌تو PASS است و مسیر Headerها با Worktree انتخاب‌شده هم‌خوانی دارد.

### 16.24 نتیجه‌ی Golden تو‌در‌تو و اصلاح Guard مربوط به Includeهای QoS

- [x] Run `51628194930` مرحله‌ی `Run idle/reseed and Logic 3 tests` را با نتیجه‌ی Success گذراند؛ Golden تو‌در‌تو دیگر شکست Baseline ندارد.
- [x] Run مستقل `51628195840` نیز Golden را موفق اجرا کرد؛ در Baseline هم Production و هم Probe از `baseline-worktree\np-c\windivert_np_config.h` استفاده کردند و layout هر دو TU برابر بود.
- [x] گیت Logic 2 در همان Run فقط به‌دلیل تغییر فایل `QOS-c/qos_engine/wqe_nm_common.h` متوقف شد. Diff مستقیم نشان داد تنها دو include path از `../../np/...` به نام Header قابل Resolve از include path تغییر کرده‌اند؛ هیچ کد اجرایی تغییر نکرده است.
- [x] Guard اکنون این فایل را فقط با شرط برابری کامل پس از Normalize کردن همان دو include path می‌پذیرد؛ هر تغییر دیگری در فایل همچنان Fail می‌شود.
- [x] Logic 2 isolation guard و Workflow کامل در Run `51629546241` موفق شدند.

### 16.25 تفکیک Hook مستقل Pattern Memory از منطق مشترک Scheduler

- [x] Diff دقیق نشان داد تنها اختلاف `npgb_update_flow_schedule_locked` یک بلوک انتهایی `WdnpGbMemoryApplyDeadline` است؛ تمام محاسبات confidence، deadline پایه، adaptive window و منطق L0/L1/L3 قبل از آن عین Baseline هستند.
- [x] این Hook فقط وقتی `PatternMemory` فعال و mode غیرصفر باشد اجرا می‌شود؛ override واقعی فقط در mode 2 است. Config پیش‌فرض هر دو جهت mode=0 دارد.
- [x] Memory observation از Capture wrapper با selector واقعی هر جهت و logic انتخاب‌شده انجام می‌شود؛ Logic 2 نیز Hook مستقل خودش را در `windivert_np_gamebubble_logic2.inc` دارد.
- [x] `WdnpGbMemoryApplyDeadline` برای mode غیر 2، پیش‌بینی غیرفعال، جهت غیرفعال، prediction disallowed، Flow/Node نامعتبر یا logic خارج از 0..3، deadline incumbent را بدون override نگه می‌دارد.
- [x] Guard ایزولاسیون اکنون فقط همین Hook شناخته‌شده را از Scheduler حذف می‌کند و باقی بدنه‌ی Scheduler را با Baseline بایت‌به‌بایت مقایسه می‌کند؛ Hook مشاهده، default-off، fail-closed و حضور مستقل Logic 2 نیز جداگانه بررسی می‌شود.
- [x] Logic 2 isolation guard در Run `51629546241` PASS شد؛ تنها Hook مستقل Pattern Memory با تطبیق دقیق مجاز است.

### 16.26 اصلاح Guard برای تغییرات خطیِ جایگزین‌شده، نه حذف قابلیت

- [x] لاگ Run `51628587622` نشان داد Guard حذف خطوطی را گزارش می‌کرد که در واقع با نسخه‌ی حافظِ قابلیت جایگزین شده‌اند؛ فهرست حذف‌ها دقیقاً 13 خط شناخته‌شده در 5 فایل بود.
- [x] این 13 خط به‌صورت allowlist دقیق ثبت شدند: دو تغییر مسیر Include، گسترش کلیدهای Boolean config، متغیر generation، دو شرط Tick برای حفظ override فعال Memory و افزایش ظرفیت بافر Stats.
- [x] Guard اکنون تمام خطوط حذف‌شده در Protected Paths را با همین فهرست دقیق مقایسه می‌کند؛ هر خط حذف اضافی همچنان Fail می‌شود.
- [x] شرط‌های جایگزین Tick، `MemoryOverrideActive == 0u` برای TX/RX، وجود `memory_generation` و cap جدید 22000 به‌صورت مستقل Assert می‌شوند؛ بنابراین حذف رفتار Tick یا حفظ‌نشدن Override پذیرفته نمی‌شود.
- [x] Logic 2 isolation guard و کل CI پس از اصلاح در Run `51629546241` PASS شدند.

### 16.27 نتیجه‌ی Guard ایزولاسیون Logic 2 پس از اصلاح

- [x] Run `51629546241` / Job `159585175445`: Idle/Reseed و Logic 3 tests موفق.
- [x] همان Job: Production GameBubble translation unit compile موفق.
- [x] همان Job: IPv6 parser integration موفق.
- [x] همان Job: Logic 2 production-path isolation guard موفق؛ بلوک مستقل Pattern Memory با بررسی دقیق مجاز شد و تمام بخش‌های protected غیر از آن با Baseline یکسان ماندند.
- [x] همان Run: GCC Logic 3، DNS Cache Bridge و Local-layout staging validation همگی موفق.
- [x] Run `51629566354` و تأیید مجدد روی آخرین HEAD در Run `51629957977`: Golden مستقل ویندوز و تست‌های Pattern Memory Python هر دو موفق.
- [x] Syntax-only MSVC روی Staging در Job `159585175445`: تعداد 110/118 واحد Compile شدند؛ 8 واحد وابسته به فایل‌های Local-only قابل تأیید نبودند. گیت Include/Syntax با همین محدودیت PASS شد.
- [x] Build کامل DLL در همان Job به‌درستی SKIP شد، چون Inventory کامل نیست؛ هیچ ادعای Build کامل DLL ثبت نمی‌شود.

### 16.28 اضافه‌کردن C Runtime Test برای Pattern Memory

- [x] تست C مستقل `tests/gamebubble_memory_runtime_test.c` اضافه شد؛ فقط Memory module را لینک می‌کند و به مسیر Packet یا منطق پیش‌بینی دست نمی‌زند.
- [x] تست شامل default-off، فایل خراب در Startup، دیتابیس خالی fail-closed، Override فعال Logic 0، رد Logicهای غیرفعال 1/2/3، mode-1 observe-only، غیرفعال‌بودن predictive/direction، cold-arm opt-in و inbound/outbound isolation است.
- [x] تست hot reload معتبر و افزایش Generation، رد reload خراب و حفظ Snapshot قبلی، و اجرای هم‌زمان 4 Worker با Flow state مستقل را پوشش می‌دهد.
- [x] Harness پایتون `tools/tests/test_gbmem_c_runtime.py` دیتابیس‌های واقعی GBPM را با Builder پروژه می‌سازد، روی Windows/MSVC تست C را Compile/Run می‌کند و در محیط‌های بدون MSVC به‌صورت Skip باقی می‌ماند.
- [x] اجرای Windows/MSVC موفق شد: تست `test_load_fail_closed_logic_masks_reload_and_concurrency` با نتیجه `ok` اجرا شد؛ کل مجموعه Python ویندوز `25/25` موفق بود (Run `51630616447`).

### 16.29 تأیید C Runtime و Regression پس از اضافه‌شدن تست حافظه

- [x] Run `51630616447` / Job `159588714950`: Windows Golden موفق و `25/25` تست Python موفق؛ C Runtime test شامل load/fail-closed/logic masks/hot reload/corrupt reload/4-worker concurrency با نتیجه `ok`.
- [x] Run `51630500596`: تمام چهار Job Regression موفق (GCC Logic 3، DNS Cache Bridge MSVC، Local-layout Staging MSVC و GameBubble regressions MSVC).
- [x] GameBubble idle-reseed و Logic 2 production-path isolation هر دو PASS شدند؛ Syntax-only تعداد `110/118` واحد را Compile کرد و 8 واحد Local-only را نتوانست تأیید کند.
- [x] Build کامل DLL به‌علت Inventory ناقص به‌درستی SKIP شد؛ این مرحله هنوز فقط با فایل‌های واقعی Local-only قابل تکمیل است.

### 16.30 تست مستقل Trace Ring Full و Shutdown

- [x] Hookهای تست فقط با `WDNP_GB_TRACE_TEST_HOOKS` کامپایل می‌شوند؛ در Build عادی هیچ symbol یا branch اضافه نمی‌شود.
- [x] تست C با Pause کنترل‌شده‌ی Writer، Ring اصلی و Baseline را دقیقاً Full می‌کند، یک Record را از هر کدام Drop می‌کند، Cursorها را بدون Reset کردن شمارنده‌ها به حالت خالی برمی‌گرداند و Writerها را Resume می‌کند.
- [x] تست بعد از Resume دوباره Record عادی می‌نویسد، سپس Stop/Flush را اجرا و Header/Record/Footer فایل GBTR و Footer فایل CSV Baseline را از روی دیسک اعتبارسنجی می‌کند.
- [x] Harness ویندوز/MSVC در `tools/tests/test_gbtrace_c_runtime.py` با Shim محدود Control Center اضافه شد؛ این Shim فقط برای تست مستقل است و جایگزین فایل‌های Local-only Build اصلی نیست.
- [x] اجرای Windows/MSVC موفق شد؛ `test_primary_and_baseline_ring_full_drop_resume_and_shutdown` با نتیجه `ok` اجرا شد و کل مجموعه Python ویندوز `27/27` موفق بود (Run `51631416035`).

- [x] اولین اجرای Harness در Run `51631241171` پیش از اجرای تست به‌دلیل ترتیب Include در فایل تست (Windows قبل از Winsock2) در Compile شکست خورد؛ Header order در فایل تست اصلاح شد و Winsock2 اکنون پیش از Windows وارد می‌شود.
- [x] اجرای مجدد MSVC پس از اصلاح Include order موفق شد؛ Python ویندوز 27/27 و Trace Ring C runtime PASS (Run `51631416035`).

### 16.31 نتیجه‌ی Trace Ring Runtime و Regression کامل روی آخرین تغییرات

- [x] Run `51631416035` / Job `159591376462`: Golden مستقل موفق و Python ویندوز `27/27` موفق؛ هر دو C Runtime test مربوط به Pattern Memory و Trace Ring اجرا و PASS شدند.
- [x] Trace test ثابت کرد Ring اصلی و Baseline در حالت Full هرکدام Drop را ثبت می‌کنند، بعد از خالی‌سازی کنترل‌شده دوباره Record می‌پذیرند و Footer/Record count فایل‌ها پس از Stop صحیح است.
- [x] همان Run: چهار Job Regression موفق شدند؛ GCC Logic 3، GameBubble MSVC regressions، Local-layout staging MSVC و DNS Cache Bridge MSVC.
- [x] Logic 2 production-path isolation، Golden تو‌در‌تو، Idle/Reseed، Compile واحد تولیدی GameBubble و IPv6 parser integration در Regression موفق شدند.
- [x] Syntax-only Staging PASS با محدودیت 110/118؛ 8 واحد وابسته به فایل‌های Local-only هنوز قابل تأیید نیستند. Build کامل DLL به‌دلیل Inventory ناقص SKIP شد.
- [ ] Build کامل DLL روی چیدمان واقعی Local-only کاربر؛ 8 واحد وابسته به فایل‌های Local-only هنوز در CI قابل Compile نیستند.
- [x] Golden مستقل bit-identical برای Logic 2 در بخش 16.32 تکمیل و در CI تأیید شد.
- [ ] تست Runtime واقعی CS2/Valorant همچنان نیازمند اجرای بازی و داده‌ی واقعی کاربر است.
- [~] سنجش overhead حافظه/CPU طبق درخواست کاربر از محدوده‌ی این مرحله خارج شد و کار معوق محسوب نمی‌شود.

### 16.28 تست Native برای Runtime دیتابیس Pattern Memory

- [x] تست Native ویندوز اضافه شد: `tests/gamebubble_pattern_memory_runtime_test.c`.
- [x] تست Python اجراکننده‌ی MSVC اضافه شد: `tools/tests/test_gbmem_runtime.py`. در CI ویندوز، همان `unittest discover` آن را به‌صورت خودکار اجرا می‌کند؛ در محیط بدون MSVC به‌صورت Skip گزارش می‌شود.
- [x] سناریوهای تست: بارگذاری GBPM معتبر، تولید Shadow prediction از Prefix معتبر، عدم تغییر Deadline در Mode=1، Fail-closed در صورت `prediction_allowed=false`، رد فایل با CRC خراب بدون تغییر Generation، Hot-Reload دیتابیس معتبر بعدی و خواندن هم‌زمان Stats/Generation توسط چهار Reader.
- [x] این تست فقط API مستقل `windivert_np_gamebubble_memory.c` را فراخوانی می‌کند؛ هیچ تابع Logic 0/1/2/3 یا Packet-path را تغییر نمی‌دهد.
- [x] Run `51632537019` / Job `159595121325`: Golden ویندوز و کل تست‌های Python ویندوز موفق شدند؛ Native Runtime Test نیز با MSVC Compile و اجرا شد و سناریوهای startup/shadow/CRC-fail-closed/hot-reload/concurrent readers را PASS کرد.
- [x] همان Run / Job `159595121558`: کل تست‌های Python روی Ubuntu نیز PASS شدند.
- [x] Readerهای Native در نسخه‌ی نهایی تا پایان هر دو تعویض دیتابیس فعال می‌مانند؛ نتیجه‌ی PASS مربوط به Commit `0ab6096dd900440f6b5f851c5e377811be05bab7` است.

- [x] بررسی CI روی Commit `0ab6096` یک ایراد صرفاً در Harness نشان داد: Include تست Native مسیر نسبی `../np-c` داشت و با قرارداد Local-layout مخزن مغایر بود؛ Include به نام Header تغییر کرد و همان `/I np-c` موجود در دستور MSVC آن را resolve می‌کند.
- [x] Run `51632749950` روی Commit `a5705d87`: Native Runtime Test، Golden مستقل ویندوز و تمام Python tests در Windows/Ubuntu موفق شدند.
- [x] Run `51632749939` روی همان Commit: Logic 2 production-path isolation، Regressionهای MSVC، DNS Cache Bridge compile، Local-layout validation و GCC Logic 3 math tests همگی موفق شدند.
- [x] Syntax-only پروژه: 110/118 واحد Compile شدند؛ 8 واحد به وابستگی‌های Local-only محیط واقعی نیاز دارند. Build کامل DLL به‌درستی SKIP شد؛ بنابراین Build کامل DLL تأییدشده نیست.

### 16.29 وضعیت نهایی اجرای CI بعد از اصلاح Harness

- [x] ایراد مسیر Include تست Native رفع شد؛ Local-layout contract در Run `51632749939` موفق است.
- [x] Runtime Test روی MSVC در Run `51632749950` موفق است؛ نسخه‌ی نهایی Readerهای هم‌زمان هنگام جایگزینی فایل فعال بودند.
- [x] هیچ فایل Production Logic 0/1/2/3 برای افزودن این تست‌ها تغییر نکرده است.
- [ ] 8 واحد Local-only و Build کامل DLL همچنان نیازمند Inventory واقعی سیستم ویندوز کاربر هستند؛ از CI فعلی نمی‌توان Build کامل DLL را نتیجه گرفت.



### 16.32 تکمیل Golden مستقل Logic 2 و جمع‌بندی محدوده‌ی Pattern Memory

- [x] Golden probe اکنون selectorهای 0، 1، 2 و 3 را برای هر دو جهت TX/RX و چهار Trace شامل idle-gaps، timestamp-rollback، bursts و change-points اجرا می‌کند.
- [x] برای Logic 2، baseline به Commit `c6ca4a996e11a9018f466ce24a2cb43a9c32d3d6` منتقل شد؛ این baseline دارای مسیر مستقل Scheduler Logic 2 است و برای مقایسه‌ی رفتار همان مسیر مناسب است.
- [x] در مقایسه‌ی Logic 2، ستون‌های A/B telemetry خنثی نگه داشته می‌شوند، چون baseline انتخاب‌شده پیش از اضافه‌شدن counterهای مستقل Logic 2 است؛ پیش‌بینی، deadline و confidence به‌صورت bit-identical مقایسه می‌شوند. A/B counters برای selectorهای 0/1/3 همچنان مقایسه می‌شوند.
- [x] Run `51635021234` روی Commit `260f7bca`: Golden چهار Logic با نتیجه‌ی PASS و Python ویندوز `27/27` با نتیجه‌ی PASS؛ Runtime testهای Pattern Memory و Trace Ring نیز اجرا شدند.
- [x] Run `51635021267` روی همان Commit: هر چهار Job Regression موفق شدند (GameBubble MSVC، Local-layout staging، DNS Cache Bridge MSVC و GCC Logic 3). Syntax-only تعداد `110/118` واحد را Compile کرد؛ 8 واحد Local-only باقی ماندند و Build کامل DLL به‌درستی SKIP شد.
- [x] Run `51635329203` روی Commit `ff7dee72`: Golden چهار Logic و Python testهای Pattern Memory در Windows و Ubuntu موفق شدند؛ Python شامل `27/27` تست ویندوز و هر دو C Runtime test است.
- [x] هیچ کد تولیدی Logic 0/1/2/3 برای گسترش Golden تغییر نکرد؛ تغییرات این مرحله محدود به probe، اسکریپت Golden و نام مرحله‌ی CI بود.
- [x] سنجش مصرف CPU/RAM طبق درخواست کاربر از محدوده‌ی اجرا حذف شد؛ هیچ ادعایی درباره‌ی overhead یا کارایی CPU/RAM ثبت نمی‌شود.
- [x] Build کامل DLL نیز طبق درخواست کاربر از محدوده‌ی این مرحله خارج شد؛ 8 واحد Local-only در Syntax-only قابل Compile نبودند، اما این موضوع مانع تست‌های مستقل Pattern Memory و Golden نیست. هیچ ادعای Build کامل DLL ثبت نمی‌شود.
- [ ] تنها تأیید عملی باقی‌مانده: تست Runtime داخل CS2/Valorant با اجرای واقعی بازی؛ این بخش از CI قابل انجام یا اثبات نیست.
