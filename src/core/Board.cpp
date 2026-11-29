#include "Board.h"
#include "Disasm.h"
#include "Instr.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <filesystem>
#include <system_error>
#include <vector>

namespace bk {

// BK-0010 internal register addresses (octal).
enum : uint16_t {
    REG_KBD_STATUS = 0177660,
    REG_KBD_DATA   = 0177662,
    REG_SCROLL     = 0177664,
    REG_TIMER_LIM  = 0177706,
    REG_TIMER_CNT  = 0177710,
    REG_TIMER_CSR  = 0177712,
    REG_CPU_MODE   = 0177700,   // CPU_MODE — управление режимом
    REG_CPU_IVEC   = 0177702,   // CPU_IVEC — вектор прерывания рестарта
    REG_CPU_ERROR  = 0177704,   // CPU_ERROR — флаги ошибок
    REG_PORT       = 0177714,
    REG_SYS        = 0177716,
    START_VECTOR   = 0100000,
    START_VECTOR11 = 0140000,   // БК-0011М: 0177716 читается как 0140000 — БОС
};

// 1801VM1 timer control-register bits (ported from the reference bk/timer.c).
enum : uint8_t {
    TIM_CONTINUOUS = 0002, // CAP: free-running (count without reload)
    TIM_ENBEND     = 0004, // MON: allow setting the FL/END event flag
    TIM_ONCE       = 0010, // OS:  one-shot
    TIM_START      = 0020, // RUN: counting enabled
    TIM_DIV16      = 0040,
    TIM_DIV4       = 0100,
    TIM_END        = 0200, // FL:  event flag (set on underflow)
};
static constexpr uint32_t TIMER_BASE_PERIOD = 128; // f/128
// Задержка сброса флага готовности клавиатуры (бит 7 регистра 0177660) после чтения
// кода из 0177662 — поведение ВП1-014 (GID: devemu/Board.cpp:1083).
static constexpr uint64_t KBD_READY_CLEAR_TICKS = 900;

// Журналы платы — кольца ограниченной длины: старое уходит спереди.
template <class T>
static void pushCapped(std::deque<T>& q, T v, size_t cap) {
    q.push_back(std::move(v));
    while (q.size() > cap) q.pop_front();
}

uint32_t Board::timerPeriodFor(uint8_t csr) {
    uint32_t p = TIMER_BASE_PERIOD;
    if (csr & TIM_DIV16) p *= 16;
    if (csr & TIM_DIV4)  p *= 4;
    return p;
}

// Lazily advance the counter based on how many CPU ticks have elapsed. Mirrors
// bk/timer.c: the counter is only recomputed when a register is read.
void Board::timerCheck() {
    TimerState t{timerCount_, timerCsr_, timerStart_};
    const bool reload = timerAdvance(t, totalTicks_);
    timerCount_ = t.count; timerCsr_ = t.csr; timerStart_ = t.start;
    // Only reload-mode underflow is a genuine frame pacer; free-running / one-shot
    // crossings aren't per-game-frame, so we don't mark them as frame boundaries.
    if (reload) recordFrameBoundary();
}

bool Board::timerAdvance(TimerState& t, uint64_t now) const {
    if (!(t.csr & TIM_START)) return false;
    const uint64_t delta = (now - t.start) / timerPeriod_;
    if (delta == 0) return false;
    if (t.count > delta) {
        t.count -= static_cast<uint16_t>(delta);
        t.start += delta * timerPeriod_;
        return false;
    }
    // Counter reached / passed zero.
    if (t.csr & TIM_ENBEND) t.csr |= TIM_END;
    if ((t.csr & TIM_ONCE) && !(t.csr & TIM_CONTINUOUS)) {
        // Однократный режим (OS=1, CAP=0): «при достижении нуля бит RUN сбрасывается,
        // таймер ПЕРЕЗАГРУЖАЕТСЯ и останавливается» — TVE_LIMIT → TVE_COUNT
        // (04-процессор-К1801ВМ1.md, §4.4, разряд 3). Эталонный bk/timer.c оставляет
        // здесь ноль — это его ошибка: типовая идиома ожидания одновибратора
        // `CMP @#177706, @#177710 / BNE .-` (dizzy2021.bin, пауза между кадрами
        // уровня) тогда не дожидается конца периода никогда.
        t.count = timerLimit_;
        t.csr &= ~TIM_START;   // one-shot: stop
        return false;
    }
    if ((t.csr & TIM_CONTINUOUS) || timerLimit_ == 0) {
        // Free-running: the counter wraps through zero (mod 2^16), no reload.
        // This also covers reload mode with a ZERO limit: a period of one is not a
        // meaningful reload interval, so the counter behaves as a full 16-bit
        // down-counter and reads negative (bit 15) in its upper half. Games use
        // that sign bit as a pacer — e.g. VALLEY.BIN sets limit 0 and its map-music
        // loop spins on `TST @#177710; BPL` until the counter goes negative.
        // Matches the reference bk/timer.c (`timer_count = timer_setup - delta`).
        t.count = static_cast<uint16_t>(static_cast<uint32_t>(t.count) - static_cast<uint32_t>(delta));
        t.start += delta * timerPeriod_;
        return false;
    }
    // Режим перезагрузки (предел > 0): дойдя до нуля, счётчик загружается из
    // предела, и отдельного отсчёта со значением 0 НЕТ — ноль сразу сменяется
    // пределом (проверено на живой машине): 5, 4, 3, 2, 1, 5, 4… Период — ровно
    // предел; INSULT ставит предел 01200 = 640 и получает ровно кадр БК-0011М.
    // `delta` может охватить много периодов (долгий цикл между чтениями регистра),
    // поэтому сворачиваем её по модулю периода — иначе `limit - delta` ушло бы в
    // огромное число и опросный цикл «зависал» бы на секунды (Digger, 1d4128b).
    const uint32_t period = static_cast<uint32_t>(timerLimit_);
    const uint32_t rem = static_cast<uint32_t>((delta - t.count) % period);
    t.count = static_cast<uint16_t>(timerLimit_ - rem);
    t.start += delta * timerPeriod_;
    return true;
}

// Граница кадра эмулятора: на БК-0010 — синхроимпульс 037 (nVSYNC, 21-я строка гашения,
// до поля 43 строки; прерывания у БК-0010 он не даёт), на БК-0011М — момент кадрового
// прерывания, VGATE + 452 CLKIN,
// строка 256, CLKIN 324 (Vp037::IRQ11_CLKIN). Видимые строки предыдущего кадра к этому времени уже
// пройдены, так что дорисовываем хвост и начинаем новый кадр с нулевой строки.
void Board::beginFrameRaster(int over) {
    if (scanlineRender_) {
        renderRasterTo(Screen::TEX_H, 0);
        renderedLine_ = 0; renderedWord_ = 0;
    }
    latchScroll();
    scrollLatched_ = false;
    // Где в развёртке граница кадра: на БК-0011М — кадровое прерывание через строку после
    // начала кадрового гашения (снято по заставке Prince of Persia), на БК-0010 — nVSYNC
    // (RTL 037).
    vp037_.syncToLine(bk11() ? Vp037::IRQ11_LINE : Vp037::VSYNC_LINE);
    if (bk11()) vp037_.tick(Vp037::IRQ11_CLKIN);
    vpHalf_ = 0;
    // Граница кадра пришлась на середину команды: луч уже ушёл от неё на `over` тактов.
    if (over > 0) {
        vpHalf_ = over * (2 * CLKIN_HZ / cpuFreqHz_);
        vp037_.tick(vpHalf_ >> 1);
        vpHalf_ &= 1;
    }
}

// Граница кадра по абсолютному счёту тактов: каждый кадр — ровно ticksPerFrame() от
// начала предыдущего. Кадр гоняют командами, и последняя перелетает границу на
// несколько тактов (плюс вход в кадровое прерывание); раньше этот перелёт терялся,
// кадр эмулятора выходил длиннее кадра 037 на десятки тактов, и всё, что держится за
// таймер ВМ1 (а не за кадровое прерывание), уползало по экрану — в INSULT (часть 19)
// полоса смены палитры за минуту доползала от бегущей строки до верха экрана. Перелёт
// переносится в следующий кадр; если граница прошла давно или ещё не наступила (шаг в
// отладчике, пауза, снимок, останов в загрузчике) — кадр начинается заново.
void Board::beginFrame() {
    // Команда 037 контроллера AZБК: перезапуск машины — на границе кадра, вне команды.
    if (azResetPending_) reset();
    tape_.poll(totalTicks_);
    mouse_.frame();
    const uint64_t T = static_cast<uint64_t>(ticksPerFrame());
    uint64_t start = frameEnd_;
    if (totalTicks_ < frameEnd_ || totalTicks_ - frameEnd_ >= T) {
        // Окна 037 и развёртку ведут одни и те же счётчики 037, так что фаза окон
        // относительно луча постоянна: новый кадр начинается на том же такте периода
        // окон, что и от сброса, иначе тайминг раскладки по строкам зависел бы от того,
        // где прервали прогон (останов в загрузчике, отладчик).
        const uint64_t P = static_cast<uint64_t>(busPeriodTicks());
        const uint64_t r = (totalTicks_ + static_cast<uint64_t>(busSkew_)) % P;
        start = totalTicks_ >= r ? totalTicks_ - r : totalTicks_;
    }
    frameEnd_ = start + T;
    beginFrameRaster(static_cast<int>(totalTicks_ - start));
    deliverFrameInterrupts();
}

// Догнать отрисовку до строки `line`, слова `word` (всё ДО этой точки луч уже
// прошёл). Строки за пределами видимого поля (гашение) не рисуются.
void Board::renderRasterTo(int line, int word) {
    latchScroll();
    if (line < 0) return;                       // луч ещё в кадровом гашении
    if (line >= Screen::TEX_H) { line = Screen::TEX_H; word = 0; }
    // Смещение — защёлкнутое на синхроимпульсе; бит 9 (малый экран) 037 смотрит вживую.
    const uint16_t scroll = static_cast<uint16_t>((scroll_ & 01000) | (rasterScroll_ & 0377));
    while (renderedLine_ < line) {
        screen_.renderSpan(mem_, renderedLine_, scroll, renderedWord_, Screen::WORDS_PER_LINE);
        ++renderedLine_;
        renderedWord_ = 0;
    }
    if (renderedLine_ == line && line < Screen::TEX_H && word > renderedWord_) {
        if (word > Screen::WORDS_PER_LINE) word = Screen::WORDS_PER_LINE;
        screen_.renderSpan(mem_, line, scroll, renderedWord_, word);
        renderedWord_ = word;
    }
}

// Запись в регистр экрана (0177662 на 11М, 0177664). На шине она идёт последним
// обменом команды, то есть почти в её конце, а ioWrite зовётся из середины исполнения,
// пока луч ещё стоит на начале команды. При построчной отрисовке это сдвигало смену
// палитры на 5..6 слов строки раньше, поэтому внутри команды запись откладывается до
// конца команды (applyRasterPending), а вне её (отладчик, тесты) применяется сразу.
void Board::rasterWrite(uint16_t addr, uint16_t value) {
    if (inStep_ && scanlineRender_) {
        if (rasterPending_) applyRasterPending();   // две записи в одной команде — редкость
        rasterPending_ = true;
        pendingAddr_ = addr;
        pendingVal_ = value;
        pendingLogged_ = ioLogOn_ && !ioLog_.empty() && ioLog_.back().addr == addr
                         && ioLog_.back().tick == totalTicks_ && !ioLog_.back().isRead;
        return;
    }
    flushRaster();
    applyRasterValue(addr, value);
}

void Board::applyRasterPending() {
    rasterPending_ = false;
    flushRaster();
    applyRasterValue(pendingAddr_, pendingVal_);
    if (pendingLogged_ && !ioLog_.empty() && ioLog_.back().addr == pendingAddr_) {
        ioLog_.back().line = static_cast<int16_t>(vp037_.scanline());   // где запись вступила в силу
        ioLog_.back().word = static_cast<uint8_t>(vp037_.lineWord());
    }
}

// Запись в 0177664 посреди поля видна только со следующего кадра (SCROLL_LATCH_LINE).
void Board::latchScroll() {
    if (!scrollLatched_ && vp037_.fieldLine() >= Vp037::SCROLL_LATCH_LINE - Vp037::LINES_PER_FRAME) {
        rasterScroll_ = scroll_;
        scrollLatched_ = true;
    }
}

void Board::applyRasterValue(uint16_t addr, uint16_t value) {
    if (addr == REG_SCROLL) { latchScroll(); scroll_ = value; vp037_.setM256(scroll_ & 01000); }
    else { reg662_ = value; apply662(); }
}

// Догнать растр до текущего положения луча — перед сменой палитры/экрана/скролла,
// чтобы уже пройденная лучом часть кадра осталась нарисованной старыми значениями.
void Board::flushRaster() {
    if (scanlineRender_) renderRasterTo(vp037_.fieldLine(), vp037_.lineWord());
}

// Чередование кадров видно, только если смотреть КАЖДЫЙ кадр, а GUI, снимки и MCP берут
// экран когда придётся. Поэтому кадр запоминается здесь, на границе; при покадровой
// отрисовке — исходником (экранное ОЗУ и регистры), рисуется он при показе.
void Board::captureFrame() {
    if (scanlineRender_) {
        flushRaster();
        giga_.push(screen_.pixels());
    } else {
        screen_.setScroll(scroll_);
        giga_.push(screen_, mem_.videoRam());
    }
}

// Record a frame-synchronisation boundary at the current tick (deduped, capped).
// The timer may cross zero several times between two register reads, but a game
// paces one frame per crossing it observes, so one boundary per timerCheck edge
// is the right granularity for marking frames.
void Board::recordFrameBoundary() {
    if (!frameTicks_.empty() && frameTicks_.back() == totalTicks_) return;
    pushCapped(frameTicks_, totalTicks_, 8192);
}

void Board::timerSetMode(uint8_t mode) {
    timerPeriod_ = timerPeriodFor(mode);
    // Real BK behaviour (verified against the GID BKemu core, CCPU::SetSysRegs):
    // ANY write to the control register reloads the counter from the limit — not
    // only on a stopped→running transition. Games rely on this to re-arm the
    // period while the timer keeps running: e.g. VALLEY.BIN's note player writes
    // limit = counter + note_period then rewrites the control register every note,
    // so the reload here is what makes the note period set the tone pitch.
    timerCount_ = timerLimit_;
    timerStart_ = totalTicks_;
    timerCsr_ = mode;
}

// Команда RESET сбрасывает периферию (на PSW она НЕ влияет). Состав — как у GID
// (devemu/Board.cpp:716-732): запрет прерываний от клавиатуры («проверено»),
// обнуление выходного регистра порта и динамика, останов таймера. Входной регистр
// порта (джойстик) не трогаем: это живые линии, а не защёлка.
void Board::resetDevices() {
    kbdStatus_ = 0100;          // бит 6 = маска прерываний: 1 — запрещены
    keyIntPending_ = false;
    kbdReadyClearAt_ = 0;
    portOut_ = 0;
    speaker_ = 0;
    sysWriteFlag_ = false;
    cpuMode_ = 0;
    // Таймер останавливается, но счётчик остаётся прежним: «сброс по входам nINIT и
    // nDCLO никак не изменяет состояние регистра TVE_COUNT» (описание К1801ВМ1, §6.6).
    // timerSetMode() здесь не годится — запись в TVE_CSR копирует предел в счётчик.
    timerCheck();               // досчитать счётчик до текущего такта
    timerCsr_ = 0;
    timerPeriod_ = timerPeriodFor(0);
    timerStart_ = totalTicks_;
    // AY на порту УП сбрасывается тем же INIT: контакт А1 «СБРОС» разъёма УП идёт прямо
    // от вывода INIT процессора (БК-docs §13.1.2), и сопроцессор, подключённый как
    // положено, обнуляет все регистры — звук смолкает. Так глушат музыку программы
    // (INSULT: подпрограмма 035204 начинается с RESET), так делает и GID
    // (ResetDevices). На плате «2AY» после сброса выбран первый чип.
    ay_.reset();
    ay2_.reset();
    aySel_ = 1;
    tsChip_ = 0;
    // Регистра режима СМК команда RESET НЕ касается. Она дёргает шинный СБРОС
    // (INIT, контакт Б19), а в прошивке ПЛИС реплики это отдельный сигнал
    // (`reset <= not rst_n`); `extended_reg` обнуляется только по `btn_reset` с
    // контакта А1 (ОСТ). Программа, выполнившая RESET в режиме ОЗУ10, карту
    // памяти не теряет. Режим сбрасывают включение питания и «СТОП» — см.
    // powerOn() и pressStop().
}

Board::Board() {
    romSyms_.setFallback(&sysSyms_);
    mstdSyms_.setFallback(&sysSyms_);
    mem_.setIoBus(this);
    cpu_.setResetHook([this]() { resetDevices(); });
    cpu_.setHaltHook([this]() { consoleEntry(); });
    // Feed the access heatmap (no-op unless the trace is enabled) and the
    // data watchpoints (no-op unless any are set).
    mem_.setBusErrorHook([this](uint16_t) { busErrorPending_ = true; });
    mem_.setAccessHook([this](uint16_t a, bool w, bool b) {
        trace_.access(a, w, b);
        if (!watchpoints_.empty()) checkWatch(a, w, b);
        // Тайминг: журнал обменов команды для модели шины (см. busClass).
        if (nAcc_ < kMaxAcc) acc_[nAcc_] = {a, w, busClass(a, w)};
        ++nAcc_;
        // Журналу НГМД нужен адрес команды, которая лезет в его регистры.
        if (diskOn_ && (a == Kngmd::REG_CTRL || a == Kngmd::REG_DATA)) kngmd_.fdd().setContextPc(curInstrPc_);
    });
    // Смена режима СМК-512 на БК-0011М переключает и окно 1 машины (сигнал ВЭД).
    smk_.setModeHook([this]() { syncSmk11(); });
    // Intercept EMT 36 (tape/disk file I/O) and serve it from the host CWD.
    cpu_.setEmt36Hook([this]() { return handleEmt36(); });
    // AZБК: его AY — те же два чипа, что на порту 0177714 (у GID тоже), ЦАП — свой канал.
    az_.ayWrite = [this](int chip, bool address, uint8_t v) {
        Ay8910& ay = chip ? ay2_ : ay_;
        if (address) ay.writeAddress(static_cast<uint8_t>(v & 017)); else ay.writeData(v);
        if (chip && !ay2Seen_) { ay2Seen_ = true; syncSound(); }
    };
    az_.ayModel = [this](bool ym) { ay_.setYm(ym); ay2_.setYm(ym); };
    az_.sound = [this](double l, double r) { sound_.setAzLevel(l, r); };
    az_.irq2 = [this]() { irqFramePending_ = true; };
    az_.irqVector = [this]() { azIrqPending_ = true; };
    az_.resetMachine = [this]() { azResetPending_ = true; };
}

// Кто отвечает на обмен. ДОЗУ БК (A15=0, оба банка) обслуживает 037 через своё
// окно. Регистры В-В (от 0177600) и ОЗУ СМК-512 отвечают сразу. ПЗУ (К1801РЕ2 БК, а
// заодно ПЗУ контроллеров, замеров для них нет) отвечает с задержкой: тест
// tests/hw/ROMIO.BIN на реальной БК-0010-01 в фазе 1 показал, что чтение из ПЗУ
// на окно 037 медленнее чтения из В-В (docs/slow-memory-timing.md).
uint8_t Board::busClass(uint16_t addr, bool write) const {
    // Обмен, который обслужил AZБК: запись и регистры — быстрые, как ОЗУ СМК; чтение из
    // окна памяти отвечает позже, как ПЗУ (AZHWT на БК-0011М с платой: 8000 чтений
    // MOV (R1),R0 — 1795 тиков таймера /128 при 1501 у «быстрой» памяти и 1793 у ПЗУ).
    if (azOn_ && az_.serves(addr, write)) return (!write && addr < 0177000) ? BusRom : BusFast;
    if (bk11()) {
        // БК-0011М: всё ОЗУ (и страницы в окне 1) — ДОЗУ за 037; ПЗУ и пустые розетки — ПЗУ;
        // ОЗУ СМК-512 отвечает сразу, как и на БК-0010.
        if (addr >= 0177600) return BusFast;
        if (smkOn_ && smkRamAccess(addr, write)) return BusFast;
        if (diskOn_ && addr >= Kngmd::ROM_FIRST && addr <= Kngmd::ROM_LAST) return BusRom;
        return mem_.isRam(addr) ? BusDram : BusRom;
    }
    if (addr < 0100000) return BusDram;
    if (addr >= 0177600) return BusFast;
    if (smkOn_ && smkRamAccess(addr, write)) return BusFast;
    return BusRom;
}

// Обмен по адресу `addr` обслуживает ДОЗУ СМК-512, а не БК? Для чтения годятся
// ячейки Табл. 1 «чтение-запись» и «только чтение», для записи — «чтение-запись»
// и «только запись» (теневое ОЗУ); ПЗУ контроллера и молчащие адреса — нет.
bool Board::smkRamAccess(uint16_t addr, bool write) const {
    Smk512::Slot s{};
    if (!smk_.decode(addr, s)) return false;
    return write ? (s.cell == Smk512::Cell::Rw || s.cell == Smk512::Cell::Wo)
                 : (s.cell == Smk512::Cell::Rw || s.cell == Smk512::Cell::Ro);
}

// Время идёт для всего, что вокруг процессора: луч 037 (и построчная отрисовка),
// счётчик тактов (таймер ВМ1 считается от него), динамик и AY, вращение диска,
// отложенный сброс готовности клавиатуры.
void Board::advanceDevices(int t) {
    // Фаза 037 идёт в лок-степе с ЦП — по ней рисуются строки при построчной
    // отрисовке. 1 такт ЦП = 2 такта CLKIN на БК-0010 (3 МГц) и 1,5 на БК-0011М
    // (4 МГц), поэтому счёт — в полутактах CLKIN с переносом остатка.
    vpHalf_ += t * (2 * CLKIN_HZ / cpuFreqHz_);
    vp037_.tick(vpHalf_ >> 1);
    vpHalf_ &= 1;
    // Луч ушёл вперёд — дорисовать пройденные строки текущим значением скролла.
    if (scanlineRender_) renderRasterTo(vp037_.fieldLine(), 0);
    totalTicks_ += static_cast<uint64_t>(t);
    sound_.feed(speaker_, t);
    // «Менестрель» в режиме «5»: фронт OUT2 правого таймера — запрос на ПРТ (IRQ2, 0100).
    if (menOn_ && menestrel_.takeIrq() && menestrel_.five()) irqFramePending_ = true;
    if (azOn_) az_.advance(t);
    // Вращение диска. Микросхема 1801ВП1-128 формирует слово за 64 мкс (192 такта
    // при 3 МГц), и драйвер обязан успевать за этим темпом по флагу TR. Крутим
    // ПОСЛЕ КАЖДОЙ команды, а не раз в кадр: опросный цикл драйвера — три-четыре
    // команды, и раз в кадр он не увидел бы ни одного слова.
    if (diskOn_) {
        const uint64_t period = fddPeriod();
        if (totalTicks_ > fddNextTick_ + period * 64)
            fddNextTick_ = totalTicks_;   // большой разрыв (снимок, пауза) — не догоняем
        while (totalTicks_ >= fddNextTick_) {
            kngmd_.fdd().periodic();
            fddNextTick_ += period;
        }
    }
    // Отложенный сброс флага готовности клавиатуры (см. ioRead REG_KBD_DATA).
    if (kbdReadyClearAt_ && totalTicks_ >= kbdReadyClearAt_) {
        kbdStatus_ &= ~0200;
        kbdReadyClearAt_ = 0;
    }
}

// Простой по WAIT: команд нет, но время идёт. Раньше остаток кадра просто
// пропускался — и вместе с ним звук (AY-музыка по прерыванию звучала обрывками),
// вращение диска, таймер и луч. Запросы прерываний разбираются так же, как после
// команды: клавиатура может разбудить процессор посреди кадра.
int Board::idleTicks(int t) {
    advanceDevices(t);
    if (irqFramePending_ || keyIntPending_ || stopPending_ || busErrorPending_ || azIrqPending_) {
        const int it = tryDeliverInterrupts();
        if (it) { advanceDevices(it); t += it; }
    }
    return t;
}

// Execute one instruction with sound + trace bookkeeping. Returns ticks.
int Board::stepCore() {
    uint16_t pcBefore = cpu_.pc();
    // К моменту ioRead/ioWrite регистр PC уже уехал за слова операндов, поэтому
    // лог обращений к В-В берёт адрес инструкции отсюда (тот же приём, что и
    // watchPc_ для точек наблюдения).
    curInstrPc_ = pcBefore;
    trace_.exec(pcBefore);
    watchArmed_ = false;
    uint16_t ir = arb037_ ? mem_.peekWord(pcBefore) : 0;
    nAcc_ = 0;
    inStep_ = true;
    int t = cpu_.step();
    inStep_ = false;
    const bool tTrap = cpu_.traceTrapped();   // итог самой команды — без входа в ловушку T
    instrEndPc_ = tTrap ? cpu_.tracePc() : cpu_.pc();
    instrEndSp_ = static_cast<uint16_t>(cpu_.sp() + (tTrap ? 4 : 0));
    if (watchArmed_) watchPc_ = pcBefore;   // the instruction that triggered a watch
    if (arb037_) t = busTicks(ir, t);
    trace_.ticks(pcBefore, t);
    advanceDevices(t);
    if (rasterPending_) applyRasterPending();   // запись в регистр экрана — в конце команды
    // Взведённые запросы разбираются после КАЖДОЙ команды, а не раз в кадр: иначе
    // программа, открывшая маску в середине кадра, ждала бы следующего кадра.
    if (irqFramePending_ || keyIntPending_ || stopPending_ || busErrorPending_ || azIrqPending_) {
        const int it = tryDeliverInterrupts();
        if (it) { advanceDevices(it); t += it; }
    }
    if (trace_.enabled()) {
        uint16_t pcNow = cpu_.pc();
        int16_t delta = static_cast<int16_t>(pcNow - pcBefore);
        if (delta < 0 || delta > 6) trace_.edge(pcBefore, pcNow); // non-sequential = control flow
        trace_.profileStep(mem_.peekWord(pcBefore), pcNow, cpu_.sp(), t); // flame-graph CCT
    }
    return t;
}

// Время команды по модели шины ВМ1 (Vm1Timing.h) по журналу её обменов. Команды,
// для которых расписания нет или обмены на него не легли (HALT, WAIT, RESET, MARK,
// недопустимые коды, EMT 36 с перехватом), идут по таблице: `timingFor` + штраф
// 037 за чтение ДОЗУ, а целиком в быстрой памяти — `timingFast`.
int Board::busTicks(uint16_t ir, int tableTicks) {
    Vm1Sched sched;
    uint8_t cls[1 + 7];
    int from = 1;
    const bool trap = cpu_.traceTrapped();
    if (nAcc_ > 0 && nAcc_ <= kMaxAcc && !acc_[0].write && !cpu_.halted() && !cpu_.waiting()
        && vm1Schedule(ir, sched)) {
        cls[0] = acc_[0].cls;
        if (mapAccesses(sched, from, cls) && (trap ? nAcc_ - from == 4 : from == nAcc_)) {
            const int t = busStep(sched, cls, totalTicks_);
            if (!trap) return t;
            const int it = interruptTicks(false, cpu_.tracePc(), from, totalTicks_ + t, -1);
            if (it >= 0) return t + it;
        }
    }
    prevTeDram_ = prevTeFast_ = 0;
    bool dramRead = false, allFast = nAcc_ > 0;
    for (int i = 0; i < nAcc_ && i < kMaxAcc; ++i) {
        if (acc_[i].cls == BusDram && !acc_[i].write) dramRead = true;
        if (acc_[i].cls == BusDram) allFast = false;
    }
    if (allFast) {
        return cpu_.instrTicksFast(ir) + (trap ? Cpu::INT_ENTRY_TICKS : 0);
    }
    return tableTicks + (dramRead ? Cpu::arbReadPenalty(ir) : 0);
}

// Сопоставляет обмены с шагами по порядку. Если у шага «чтение» перед записью
// чтения в журнале нет, оно берёт класс следующей за ним записи.
bool Board::mapAccesses(const Vm1Sched& s, int& from, uint8_t* cls) const {
    int i = from;
    for (int k = 0; k < s.n; ++k) {
        const char kind = s.op[k].kind;
        if (kind == 'I') { cls[1 + k] = BusFast; continue; }
        if (i >= nAcc_ || i >= kMaxAcc) return false;
        const BusAccess& a = acc_[i];
        if (kind == 'R' && a.write) {
            if (k + 1 < s.n && s.op[k + 1].kind == 'M') { cls[1 + k] = a.cls; continue; }
            return false;
        }
        if (kind != 'R' && !a.write) return false;
        cls[1 + k] = a.cls;
        ++i;
    }
    from = i;
    return true;
}

// Единица времени U — 1/12 такта ЦП: общий знаменатель четверти такта (полупериод
// CLKIN у БК-0010, где 1 такт = 2 CLKIN) и полупериода CLKIN у БК-0011М (1 такт =
// 1,5 CLKIN). Модель исходно снята для БК-0010 в четвертях такта; там все величины
// просто умножены на 3, и результаты совпадают с прежними до такта.
//
// Окна 037 решаются на полупериодах CLKIN раз в 8 CLKIN (48 U у БК-0010, 64 U у
// БК-0011М). Запрос в ДОЗУ получает окно, если пришёл не позже чем за busReqU_ до
// решающего фронта (задержка запроса в кремнии, в RTL её нет); ответ ЦП видит на
// ближайшем своём такте через busRespU_ после решения. Смещение решений — фаза
// включения питания. Быстрая память отвечает сразу: строб через 6 четвертей после
// запроса, RPLY через полутакт на чтение и такт на запись (ещё такт — у записи в
// чтении-модификации-записи). Так считает eCat3, и это даёт таблицу СМК-512. ПЗУ на
// чтении отвечает на kRomReadExtra четвертей позже, ЦП видит RPLY на фронте своего
// полутакта. Параметры БК-0011М подобраны по замерам Manwe (docs/bk0011m.md).
int Board::busStep(const Vm1Sched& s, const uint8_t* cls, uint64_t ticks, bool fromWait) {
    constexpr int64_t T = 12, Q = 3;              // такт и четверть такта в U
    const int64_t base = static_cast<int64_t>(ticks + static_cast<uint64_t>(busSkew_)) * T;
    const int64_t win = busWinU(), phi = busPhaseU();
    auto ceilTo = [](int64_t x, int64_t m) { return (x + m - 1) / m * m; };
    auto done = [&](int64_t q, char kind, uint8_t c) -> int64_t {
        if (c == BusRom && kind == 'R') return ceilTo(q + Q * (8 + kRomReadExtra), T / 2);
        if (c != BusDram) return q + Q * (kind == 'W' ? 10 : kind == 'M' ? 14 : 8);
        int64_t d = q + busReqU_;
        d += ((phi - d) % win + win) % win;
        return ceilTo(d + busRespU_, T);
    };
    int64_t ref;
    bool fast;
    bool anyDram = false;
    if (fromWait) {
        // Выход из WAIT по прерыванию: процессор стоит без предвыборки, и запись PSW в
        // стек идёт сразу. RTL ВМ1 (vm1_qbus.v, plm23_fc[2] «WAIT opcode, check irq
        // only»): фронт IRQ2 на такте 0 — DOUT первой записи на такте 10, то есть запрос
        // через 17 полутактов; при паузе W11 старт микрокода — через 6 полутактов.
        // Посреди потока команд тот же вход начинается с отброшенной предвыборки.
        ref = base + (T / 2) * 6;
        fast = false;
    } else {
        const int64_t c = done(base + busFrac_, 'R', cls[0]);   // выборка
        ref = c + T + (T / 2) * (cls[0] != BusDram ? prevTeFast_ : prevTeDram_);  // старт микрокода
        fast = cls[0] != BusDram;
        anyDram = !fast;
    }
    for (int i = 0; i < s.n; ++i) {
        const int gap = s.op[i].gap + (fast ? s.op[i].xf : 0);
        ref = done(ref + (T / 2) * gap, s.op[i].kind, cls[1 + i]);
        fast = cls[1 + i] != BusDram;
        if (i < s.n - 1 && !fast) anyDram = true;
    }
    // БК-0011М: команда, которая после обмена с ДОЗУ кончается быстрой записью
    // (MOV #n,(R0) и MOVB (R1)+,(R0) в порт 0177714), заканчивается на такт раньше —
    // так у OneChipBook, откалиброванного по замерам на БК-0011М, и у RTL ВМ1 с
    // мгновенным RPLY (хвост после быстрой записи ~11 полутактов). Иначе такая команда
    // теряет лишнее окно 037. Без обмена с ДОЗУ (всё в СМК) — прежний хвост: замеры F/G.
    const bool fastWAfterDram = bk11() && anyDram && s.n > 0 && fast && s.op[s.n - 1].kind == 'W';
    const int64_t next = ref + (T / 2) * (s.tail + (fast ? s.pfXf : 0) + s.refetch) - (fastWAfterDram ? T : 0);
    prevTeDram_ = s.early ? 2 : 0;
    prevTeFast_ = s.teFast;
    busFrac_ = static_cast<int>(next % T);
    return static_cast<int>(next / T - base / T);
}

// Вход в прерывание по шине. Обмены — от acc_[from]; если их нет или они не те
// (вектор не установлен и т.п.), остаётся `tableTicks` (-1 — сообщить вызывающему).
int Board::interruptTicks(bool iako, uint16_t pc, int from, uint64_t ticks, int tableTicks,
                          bool fromWait) {
    Vm1Sched s;
    vm1InterruptSchedule(iako, s);
    uint8_t cls[1 + 7];
    cls[0] = busClass(pc, false);
    if (!mapAccesses(s, from, cls) || from != nAcc_) return tableTicks;
    return busStep(s, cls, ticks, fromWait);
}

// Evaluate a breakpoint's optional condition (unconditional breakpoints allow).
bool Board::breakAllows(uint16_t pc) const {
    auto it = breakConds_.find(pc);
    if (it == breakConds_.end()) return true;
    const BreakCond& c = it->second;
    using L = BreakCond::Lhs;
    using O = BreakCond::Op;
    const uint32_t lhs = c.lhs == L::Reg  ? cpu_.r[c.a & 7]
                       : c.lhs == L::Word ? mem_.peekWord(c.a)
                                          : mem_.peekByte(c.a);
    switch (c.op) {
    case O::Eq: return lhs == c.val;   case O::Ne: return lhs != c.val;
    case O::Lt: return lhs <  c.val;   case O::Gt: return lhs >  c.val;
    case O::Ge: return lhs >= c.val;   case O::Le: return lhs <= c.val;
    }
    return true;
}

// Memory-access hook for data watchpoints: fires while an instruction executes,
// so it sets breakHit_ (and arms watchPc_ capture in stepCore) to stop the run.
void Board::checkWatch(uint16_t addr, bool write, bool isByte) {
    auto hit = [&](uint16_t a) {
        auto it = watchpoints_.find(a);
        if (it != watchpoints_.end() && (it->second & (write ? 2 : 1))) {
            watchHit_ = true; watchAddr_ = a; watchWrite_ = write;
            watchArmed_ = true; breakHit_ = true;
        }
    };
    hit(addr);
    if (!isByte) hit(static_cast<uint16_t>(addr + 1));
}

void Board::setMachine(Machine m) {
    machine_ = m;
    cpuFreqHz_ = bk11() ? 4000000 : 3000000;
    busReqU_  = bk11() ? bus11Req_  : 15;
    busRespU_ = bk11() ? bus11Resp_ : 33;
    sound_.setCpuFreq(cpuFreqHz_);
    tape_.setClock(cpuFreqHz_, totalTicks_);
    mem_.setBk11(bk11());
    az_.setMachine(bk11(), cpuFreqHz_);
    syncSmk11();
    setAy(bk11());
    setAy2(bk11());           // БК-0011М по умолчанию — с платой на два AY и Covox
    setCovox(bk11());
    if (azOn_) { setAy(true); setAy2(true); }   // у AZБК свои два AY
    if (!romDir_.empty()) loadRoms(romDir_);
}

bool Board::loadRoms(const std::string& romDir) {
    romDir_ = romDir;
    if (bk11()) {
        // Имена — как у GID BKemu (devemu/Config.cpp:245-259), по 8 Кбайт.
        static const struct { int slot; const char* file; } kRoms[] = {
            {Memory::ROM_BOS,    "bk11m_324_bos.rom"},
            {Memory::ROM_EXT,    "bk11m_325_ext.rom"},
            {Memory::ROM_BASIC1, "bk11m_327_basic1.rom"},
            {Memory::ROM_BASIC2, "bk11m_328_basic2.rom"},
            {Memory::ROM_BASIC3, "bk11m_329_basic3.rom"},
            {Memory::ROM_MSTD,   "bk11m_330_mstd.rom"},
        };
        bool ok = true;
        for (const auto& r : kRoms) {
            const bool got = mem_.loadRom11(r.slot, (romDir + "/" + r.file).c_str());
            if (r.slot == Memory::ROM_BOS) ok = got;
        }
        loadSysSymbols();
        return ok;
    }
    bool ok = true;
    ok &= mem_.loadRomFile(ADDR_ROM_MON, (romDir + "/monit10.rom").c_str(), 8192);
    if (focalRoms()) {
        // БК-0010 и блок МСТД: Фокал (БИС 018, код 010) и тесты (019, код 000); у розетки
        // 0140000 микросхемы нет — чтение оттуда зависает (вектор 4), как и без Бейсика.
        mem_.loadRomFile(0120000, (romDir + "/bk10_018_focal.rom").c_str(), 8192);
        mem_.loadRomFile(0160000, (romDir + "/bk10_019_mstd.rom").c_str(), 8064);
        // ПЗУ БММ «Менестреля» — в пустую розетку 0140000 (РЭ: «отсек пользователя» БК-0010,
        // блок МСТД БК-0010-01). Без файла розетка остаётся пустой.
        const bool bmm = menOn_ && mem_.loadRomFile(0140000, (romDir + "/menestrel_370.rom").c_str(), 8192);
        mem_.setAbsent10(bmm ? 0 : 1u << 6);
    } else {
        // BASIC is optional for running games but harmless; load if present.
        mem_.loadRomFile(ADDR_ROM_BASIC, (romDir + "/basic10.rom").c_str(), 24576);
        mem_.setAbsent10(0);
    }
    loadSysSymbols();
    return ok;
}

void Board::setMstd(bool on) {
    if (on == mem_.mstd()) return;
    mem_.setMstd(on);
    if (!bk11() && !romDir_.empty()) loadRoms(romDir_);
}

void Board::reset() {
    // БК-0011М с СМК-512: контроллер с ПЗУ на шине всегда (см. controllerOn); без
    // платы и без дискет — снять.
    if (bk11() && smkOn_) controllerOn();
    else if (diskOn_) {
        bool any = false;
        for (int d = 0; d < Fdd::DRIVES; ++d) any |= kngmd_.fdd().attached(d);
        any |= (smkOn_ || samara_) && ide_.any();   // винчестер грузит прошивка контроллера
        if (!any) { diskOn_ = false; updateMpi(); }
    }
    mem_.reset();
    // Включение питания сбрасывает и микросхему 1801ВП1-128 (дискеты остаются в
    // приводах): иначе после работы с диском на другой машине в ней оставались
    // флаги и поиск маркера, и загрузчик БОС на 11М дискету уже не находил.
    kngmd_.fdd().reset();
    ide_.reset(true);
    // Адрес начального пуска процессор берёт из ячейки 0177716. Обычно там ПЗУ БК
    // с адресом 0100000, но контроллер с собственной прошивкой зеркалит своё ПЗУ
    // на эту ячейку и уводит старт на себя (§17.9) — так грузится машина с СМК.
    // С AZБК — его стартовое ПЗУ в окне 15 (0177716 отвечает 0170000 до первого чтения).
    // Сброс БК — это и ResetCold платы, и перезапуск её микроконтроллера (AZ.INI заново).
    if (azOn_) { az_.coldReset(true); azIrqPending_ = false; azResetPending_ = false; }
    const uint16_t start = azOn_ ? Azbk::START_ADDRESS
                         : (diskOn_ && kngmd_.romStart()) ? kngmd_.romStart()
                         : bk11() ? START_VECTOR11 : START_VECTOR;
    // Power-up: priority 7 (all interrupts masked). The monitor lowers the
    // priority itself once it has installed its interrupt vectors.
    cpu_.reset(start, 0340);
    scroll_ = 01330;   // 0330 + бит 9: полный экран (256 строк) по умолчанию
    rasterScroll_ = scroll_; scrollLatched_ = false;
    kbdStatus_ = 0100; // bit 6 = interrupt MASK (1 = masked): power-on INIT sets it (netlist 014)
    kbdData_ = 0;
    keyIntPending_ = false;
    keyIntDeferAt_ = 0;
    irqFramePending_ = false;
    stopPending_ = false;
    busErrorPending_ = false;
    keyHeld_ = false;
    keyBitAt_ = 0;
    keyIntVec_ = 060;
    // Timer power-on state: остановлен, счётчик и предел — «все единицы».
    //
    // Регистр предела 0177706 по включении питания НЕ ОПРЕДЕЛЁН («зависит от того,
    // в какое псевдослучайное состояние встанут триггеры»; сброс его не меняет) —
    // см. docs/BK0010-hardware.md и нормативное описание блока К1801ВМ1. Эталонный
    // bk/timer.c (и BKBTL) кладут туда 011000, оставляя счётчик 0177777 — то есть
    // трактуют «неопределённое» по-разному для двух соседних регистров одного блока.
    // Берём для обоих одно и то же «все единицы»: тогда счётчик — обычный 16-битный
    // вычитающий (перезагрузка из 0177777 после нуля тождественна свободному ходу),
    // и он проходит через отрицательную половину диапазона.
    //
    // Это важно: распространённая идиома «ждать таймер» — `TST @#177710 / BPL` —
    // ждёт именно знакового бита счётчика. При пределе 011000 счётчик навсегда
    // остаётся в 0..011000, и любая программа, не программирующая предел сама,
    // виснет или молчит: так пропадала музыка «Коробейники» в tetr-music.bin,
    // где обработчик 014 сравнивает счётчик со своей константой по знаку.
    timerCsr_ = 0;
    timerCount_ = 0177777;
    timerLimit_ = 0177777;
    mouse_.clear();
    tape_.rebase(totalTicks_);         // кассета и позиция остаются, двигатель обесточен
    tape_.setMotor(false, 0);
    totalTicks_ = 0;
    frameEnd_ = 0;
    // Счёт тактов начинается заново — и вращение диска вместе с ним. Иначе следующий
    // оборот оставался «в будущем» прошлой сессии, диск не крутился, и повторный сброс
    // с дискетой в приводе (на 11М её грузит БОС) загрузку не находил.
    fddNextTick_ = fddPeriod();
    busFrac_ = 0; prevTeDram_ = prevTeFast_ = 0; busSkew_ = 0;
    timerStart_ = 0;
    timerPeriod_ = TIMER_BASE_PERIOD;
    frameTicks_.clear();
    emtLog_.clear();
    ioLog_.clear();
    spkLog_.clear();
    speaker_ = 0;
    framesSinceReset_ = 0;
    giga_.reset();
    std::memset(ioLastWrite_, 0, sizeof(ioLastWrite_));
    screen_.setScroll(scroll_);
    // БК-0011М: обе защёлки 0177716 — нули (оба окна — страница 1, ПЗУ в окне 1 нет;
    // GID Board.cpp:752), 0177662 = 047400: палитра 15, таймер выключен, экран 5.
    reg716tap_ = 0;
    reg662_ = 047400;
    if (bk11()) { mem_.setPageMap(0); apply662(); }
    else screen_.setPalette(0);
    ay_.reset(); ay2_.reset();
    ay2Seen_ = false; aySel_ = 1; tsChip_ = 0;
    syncSound();
    menestrel_.reset();
    covoxHist_ = 0; covoxN_ = 0; covoxL_ = covoxH_ = 0200; covoxStereo_ = false;
    covoxMode_ = CovoxMode::Idle;
    portReadAt_ = 0;
    sound_.setCovoxLevel(0.0);
    vp037_.reset();
    vp037_.setM256(scroll_ & 01000);   // бит 9 — полный/малый экран
    if (smkOn_) { smk_.powerOn(); smkStartMode(); }   // включение питания: ДОЗУ чисто
    trace_.reset();
}

// Мультиплексор шины МПИ (Board::MpiMux): плата СМК-512, контроллер НГМД и регистры
// НЖМД стоят на шине вместе, порядок разбора — в Board.h у MpiMux.
// ДОЗУ платы подключено по этому адресу? Ячейки «только запись» сюда не входят:
// читать их всё равно нельзя, чтение по таким адресам идёт мимо платы.
bool Board::MpiMux::smkRam(uint16_t addr) const {
    if (!smk) return false;
    Smk512::Slot s;
    return smk->decode(addr, s) && (s.cell == Smk512::Cell::Rw || s.cell == Smk512::Cell::Ro);
}

// Где именно видно ПЗУ контроллера, решает Табл. 1 платы: в режимах SYS, Std10 и
// Std11 это окно 0160000, а в SYS оно ещё и зеркалится на 0170000-0177777 —
// микросхеме ПЗУ достаются лишь младшие разряды адреса (§17.9). Зеркало закрывает
// и страницу регистров: регистры БК при этом тоже отвечают, и Memory складывает
// оба ответа монтажным ИЛИ. Вне закрытия остаются только «дыра» 0177660..0177664
// и регистры НЖМД (их изымает decode).
bool Board::MpiMux::smkRomCell(uint16_t addr) const {
    if (!smk || !fdc || Smk512::readHole(addr)) return false;
    Smk512::Slot s;
    if (!smk->decode(addr, s) || s.cell != Smk512::Cell::Rom) return false;
    // Зеркалит своё ПЗУ только плата с собственной прошивкой — та, что и старт
    // перехватывает. У простого КНГМД (драйвер 326) ПЗУ видно лишь в своём окне
    // 0160000, и подменять им ещё и 0170000 было бы выдумкой.
    return fdc->romStart() != 0 || addr <= Kngmd::ROM_LAST;
}

// Слово модели и версии СМК (0167776). На живой машине окно 0160000 занимает ПЗУ
// самой платы, и это слово там есть всегда; программы опознают плату только по нему
// (Prince of Persia для 11М: CMP @#167776,#177600 / ... #177700). Мы ставим в окно ПЗУ
// драйвера 326 — в нём по этому адресу 0, — поэтому слово отдаёт плата.
bool Board::MpiMux::smkVersion(uint16_t addr, uint16_t& value) const {
    if (!smk || addr != Smk512::REG_VERS) return false;
    Smk512::Slot s;
    if (!smk->decode(addr, s) || s.cell != Smk512::Cell::Rom) return false;
    value = Smk512::VERSION;
    return true;
}

// Регистры НЖМД на шине БК. Буферы платы инвертируют данные в обе стороны (единице
// на шине БК соответствует низкий уровень, на шине IDE — высокий; БК-docs §15.12).
// Восьмиразрядный регистр приходит на младшие линии, старшие — единицы IDE, то есть
// нули для БК (как у GID). Регистры по нечётным адресам 0177741/0177743 отдаём в обе
// половины слова: MOVB @#177743 берёт старшую, MOV — младшую, а как именно ведут
// себя неподключённые линии старшего байта на живой плате, неизвестно.
uint16_t Board::MpiMux::hddBus(uint16_t addr, uint16_t v) const {
    const uint16_t x = static_cast<uint16_t>(~v);
    return (addr & 1) && !samara ? static_cast<uint16_t>((x & 0xff) * 0x101) : x;
}

bool Board::MpiMux::mpiRead(uint16_t raw, uint16_t& value) {
    HddDrive::Reg r;
    if (hddReg(raw, r)) { value = hddBus(raw, ide->read(r)); return true; }
    const uint16_t addr = raw & ~1;
    if (fdc && (addr == Kngmd::REG_CTRL || addr == Kngmd::REG_DATA))
        return fdc->mpiRead(addr, value);          // регистры микросхемы НГМД
    if (smkRam(addr)) return smk->mpiRead(addr, value);
    if (smkVersion(addr, value)) return true;
    if (fdc && smkRomCell(addr) && fdc->romMirror(addr, value)) return true;  // зеркало ПЗУ
    if (fdc && fdc->mpiRead(addr, value)) return true;   // ПЗУ контроллера в своём окне
    return smk && smk->mpiRead(addr, value);       // слово версии СМК и прочее
}

bool Board::MpiMux::mpiPeek(uint16_t raw, uint16_t& value) const {
    HddDrive::Reg r;
    if (hddReg(raw, r)) { value = hddBus(raw, ide->peek(r)); return true; }
    const uint16_t addr = raw & ~1;
    if (fdc && (addr == Kngmd::REG_CTRL || addr == Kngmd::REG_DATA))
        return fdc->mpiPeek(addr, value);
    if (smkRam(addr)) return smk->mpiPeek(addr, value);
    if (smkVersion(addr, value)) return true;
    if (fdc && smkRomCell(addr) && fdc->romMirror(addr, value)) return true;
    if (fdc && fdc->mpiPeek(addr, value)) return true;
    return smk && smk->mpiPeek(addr, value);
}

bool Board::MpiMux::mpiWrite(uint16_t raw, uint16_t value, bool isByte) {
    HddDrive::Reg r;
    if (hddReg(raw, r)) { ide->write(r, static_cast<uint16_t>(~value)); return true; }
    // Остальным устройствам — по старому договору: слово по чётному адресу.
    const uint16_t addr = isByte ? raw : static_cast<uint16_t>(raw & ~1);
    // Регистр управления на живой плате ОДИН, поэтому запись достаётся обоим:
    // СМК защёлкивает режим, дисковод исполняет команду.
    //
    // Исключение — три такта протокола переключения памяти. На это время плата
    // БЛОКИРУЕТ регистры НГМД (§17.5), и не зря: строб «6» в младшей тетраде для
    // микросхемы 1801ВП1-128 означает «выбрать привод 1», а завершающий «MOV #0»
    // — «снять выбор и выключить двигатель». Пропусти мы их к дисководу, любое
    // переключение страниц посреди обмена рвало бы его. Ровно на этом вставала
    // ANDOS с диска LAND.bkd: она меняет страницы, пока драйвер читает сектор.
    const uint16_t a = static_cast<uint16_t>(addr & ~1);
    const bool fddReg = (a == Kngmd::REG_CTRL || a == Kngmd::REG_DATA);
    // Строб — только запись в регистр управления: слово данных с младшей тетрадой 6
    // (запись сектора) обязано дойти до дисковода.
    const bool inProtocol = smk && fddReg
        && (smk->fddBlocked()
            || (a == Kngmd::REG_CTRL && !isByte && (value & 017) == Smk512::STROBE));

    bool taken = false;
    if (smk) taken |= smk->mpiWrite(addr, value, isByte);
    if (fdc && !inProtocol) taken |= fdc->mpiWrite(addr, value, isByte);
    else if (fdc && inProtocol) taken = true;   // запись поглотила плата
    return taken;
}

bool Board::MpiMux::mpiPoke(uint16_t raw, uint16_t value, bool isByte) {
    HddDrive::Reg r;
    if (hddReg(raw, r)) { ide->write(r, static_cast<uint16_t>(~value)); return true; }
    const uint16_t addr = isByte ? raw : static_cast<uint16_t>(raw & ~1);
    if (smk && smk->mpiPoke(addr, value, isByte)) return true;
    return fdc && fdc->mpiPoke(addr, value, isByte);
}

void Board::updateMpi() {
    mem_.setBosOff(azOn_ && az_.config().noMon);
    if (azOn_) {
        symbols_.setFallback(romSymbols());
        mem_.setMpi(&az_);
        return;
    }
    mux_.smk = smkOn_  ? &smk_   : nullptr;
    mux_.fdc = diskOn_ ? &kngmd_ : nullptr;
    mux_.ide = (ide_.any() && (samara_ ? diskOn_ : smkOn_)) ? &ide_ : nullptr;
    mux_.samara = samara_;
    symbols_.setFallback(romSymbols());
    mem_.setMpi(mux_.empty() ? nullptr : &mux_);
}

// Прошивка контроллера в окно 0160000. Какое ПЗУ ставить, решает конфигурация
// машины: у платы СМК-512 своя прошивка (v2.05 с ROM-BIOS, roms/smk512.rom) — именно
// её ждут системы для БК-0010 с расширением памяти; у простого КНГМД — драйвер 326.
// Символы прошивки — файл с тем же именем и расширением .sym («имя = значение»).
// Имена из ПЗУ контроллера — только пока оно на шине (иначе там Бейсик, тесты или пусто).
// Под AZБК свои ПЗУ и окна — имён нет.
const SymbolTable* Board::romSymbols() const {
    if (azOn_) return nullptr;
    if (diskOn_) return &romSyms_;
    if (!mstdSyms_.empty()) return &mstdSyms_;
    return sysSyms_.empty() ? nullptr : &sysSyms_;
}

// Имена системных ПЗУ (monit10.sym, bk10_019_mstd.sym, bk11m_324_bos.sym). EXT БК-0011М
// не берём: оно видно лишь в окне 2, а в остальное время его имена легли бы на ОЗУ.
void Board::loadSysSymbols() {
    sysSyms_.clear();
    mstdSyms_.clear();
    sysSyms_.loadMap(romDir_ + (bk11() ? "/bk11m_324_bos.sym" : "/monit10.sym"));
    if (!bk11() && focalRoms()) mstdSyms_.loadMap(romDir_ + "/bk10_019_mstd.sym");
    symbols_.setFallback(romSymbols());
}

void Board::loadRomSymbols(const std::string& romPath) {
    romSyms_.clear();
    const size_t dot = romPath.find_last_of('.');
    const size_t slash = romPath.find_last_of('/');
    const std::string base = (dot != std::string::npos && (slash == std::string::npos || dot > slash))
                                 ? romPath.substr(0, dot) : romPath;
    romSyms_.loadMap(base + ".sym");
}

void Board::setDiskRom(const std::string& nameOrPath) {
    if (nameOrPath == diskRom_) return;
    diskRom_ = nameOrPath;
    // Прошивка уже стоит (контроллер на шине или был) — заменить со следующей загрузки.
    if (kngmd_.romLoaded()) {
        kngmd_.unloadRom();
        romSyms_.clear();
        if (diskOn_) loadControllerRom();
    }
}

std::string Board::defaultControllerRom() const {
    if (!ide_.any()) return "disk326.rom";
    return samara_ ? "samara.rom" : "smk512.rom";
}

bool Board::loadControllerRom() {
    if (!kngmd_.romLoaded()) {
        loadedRom_.clear();
        bool ok = false;
        if (!diskRom_.empty()) {
            const std::string alt = romDir_ + "/" + diskRom_;
            ok = kngmd_.loadRom(diskRom_) ? (loadRomSymbols(diskRom_), true)
               : kngmd_.loadRom(alt)     ? (loadRomSymbols(alt), true) : false;
        } else {
            // По умолчанию — драйвер 326: с ним поднимается больше образов, чем с
            // фирменной прошивкой СМК (та нужна дискам, которые зовут её ROM-BIOS,
            // и включается ключом --disk-rom smk). См. docs/floppy.md. Но драйвер
            // НЖМД есть только в прошивке контроллера винчестера — с ним ставим её.
            ok = kngmd_.loadRom(romDir_ + "/" + defaultControllerRom());
            if (ok) { loadedRom_ = defaultControllerRom(); loadRomSymbols(romDir_ + "/" + loadedRom_); }
        }
        if (!ok) {
            std::fprintf(stderr, "КНГМД: нет прошивки в %s (нужен %s)\n", romDir_.c_str(),
                         diskRom_.empty() ? defaultControllerRom().c_str() : diskRom_.c_str());
            return false;
        }
    }
    return true;
}

// Контроллер на шину. На БК-0011М с СМК-512 он стоит и без дискет: плата — это и
// контроллер НГМД со своим ПЗУ, а БОС ищет дисковод записью в 0177130 (запись СМК
// принимает) и при успехе зовёт загрузчик 0160000. Не будь там ПЗУ, БОС ушёл бы в
// пустоту вместо БЕЙСИКа.
bool Board::controllerOn() {
    if (!loadControllerRom()) return false;
    if (!diskOn_) {
        diskOn_ = true;
        fddNextTick_ = totalTicks_ + fddPeriod();
        updateMpi();
    }
    return true;
}

bool Board::attachDisk(int drive, const std::string& path, bool readOnly, int sides) {
    if (!loadControllerRom()) return false;
    if (!kngmd_.fdd().attach(drive, path, readOnly, sides)) {
        std::fprintf(stderr, "КНГМД: не удалось открыть образ %s\n", path.c_str());
        return false;
    }
    if (!diskOn_) {
        diskOn_ = true;
        fddNextTick_ = totalTicks_ + fddPeriod();
        updateMpi();
    }
    return true;
}

void Board::detachDisk(int drive) {
    kngmd_.fdd().detach(drive);
    for (int d = 0; d < Fdd::DRIVES; ++d) if (kngmd_.fdd().attached(d)) return;
    if (bk11() && smkOn_) return;         // СМК на 11М — контроллер остаётся (см. controllerOn)
    diskOn_ = false;                      // приводов не осталось — контроллер с шины
    updateMpi();
}

// Автозагрузка: управление на точку входа драйвера. Ровно то же делает человек,
// набирая в мониторе «160000G». Стек и векторы поднимает сам драйвер.
bool Board::bootFromDisk() {
    if (!diskOn_ || !kngmd_.romLoaded()) return false;
    // БК-0011М: БОС при пуске сам находит контроллер и вызывает загрузчик 0160000
    // (БК-docs §20.8) — достаточно сбросить машину с подключённым диском.
    if (bk11()) { reset(); return true; }
    // Прошивка СМК перехватывает адрес начального пуска: машина должна стартовать
    // с неё, а не с монитора, иначе своей инициализации (ROM-BIOS, векторы,
    // рабочий режим) контроллер не сделает и система с диска не поднимется.
    if (const uint16_t start = kngmd_.romStart()) {
        reset();
        return true;
    }
    cpu_.r[7] = Kngmd::BOOT_ENTRY;
    cpu_.psw = 0;                          // как при запуске программы из монитора:
                                           // плотный опросный цикл драйвер закрывает сам
    return true;
}

Board::HddController Board::resolveHddController(const std::string& path) const {
    if (hddCtl_ != HddController::Auto) return hddCtl_;
    if (ide_.any()) return samara_ ? HddController::Samara : HddController::Smk;
    return hdiLayout(path) == HddMap::Kind::Samara ? HddController::Samara : HddController::Smk;
}

bool Board::attachHdd(int unit, const std::string& path, bool readOnly, std::string* err) {
    const bool samara = resolveHddController(path) == HddController::Samara;
    std::string why;
    if (!ide_.drive(unit).attach(path, readOnly, unit == 1, &why)) {
        std::fprintf(stderr, "НЖМД: %s — %s\n", path.c_str(), why.c_str());
        if (err) *err = why;
        return false;
    }
    samara_ = samara;
    // Прошивку контроллера выбирали под другую конфигурацию — заменить.
    if (diskRom_.empty() && kngmd_.romLoaded() && loadedRom_ != defaultControllerRom()) {
        kngmd_.unloadRom();
        romSyms_.clear();
    }
    if (!controllerOn()) {
        ide_.drive(unit).detach();
        if (err) *err = "нет прошивки контроллера (roms/" + defaultControllerRom() + ")";
        return false;
    }
    updateMpi();
    return true;
}

void Board::detachHdd(int unit) {
    ide_.drive(unit).detach();
    if (ide_.any()) return;
    // Прошивка контроллера винчестера стояла ради него — вернуть драйвер 326 (его
    // поставит следующий loadControllerRom); контроллер без дискет снять, как в detachDisk.
    if (diskRom_.empty() && kngmd_.romLoaded() && loadedRom_ != defaultControllerRom()) {
        kngmd_.unloadRom();
        romSyms_.clear();
    }
    samara_ = false;
    bool any = false;
    for (int d = 0; d < Fdd::DRIVES; ++d) any |= kngmd_.fdd().attached(d);
    if ((bk11() && smkOn_) || any) controllerOn();
    else diskOn_ = false;
    updateMpi();
}

bool Board::parseMachineChoice(const std::string& s, MachineChoice& out) {
    std::string v;
    for (char c : s) if (c != '-' && c != '_' && c != ' ') v += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto is = [&](std::initializer_list<const char*> names) {
        for (const char* n : names) if (v == n) return true;
        return false;
    };
    if (is({"auto", "авто", "Авто", "АВТО"})) out = MachineChoice::Auto;
    else if (is({"bk10f", "bk0010", "0010", "focal", "фокал", "Фокал", "ФОКАЛ", "бк0010", "БК0010"}))
        out = MachineChoice::Bk0010Focal;
    else if (v.find("11") != std::string::npos) out = MachineChoice::Bk0011m;
    else if (v.find("10") != std::string::npos) out = MachineChoice::Bk0010;
    else return false;
    return true;
}

const char* Board::machineChoiceName(MachineChoice c) {
    switch (c) {
    case MachineChoice::Bk0010:      return "bk10";
    case MachineChoice::Bk0010Focal: return "bk10f";
    case MachineChoice::Bk0011m:     return "bk11m";
    default:                         return "auto";
    }
}

Machine Board::machineFor(MachineChoice c, const std::string& binPath) {
    switch (c) {
    case MachineChoice::Bk0010:      return Machine::Bk0010;
    case MachineChoice::Bk0010Focal: return Machine::Bk0010Focal;
    case MachineChoice::Bk0011m:     return Machine::Bk0011m;
    default:
        return !binPath.empty() && !binTargetsBk11(binPath) ? Machine::Bk0010 : Machine::Bk0011m;
    }
}

bool Board::parseHddController(const std::string& s, HddController& out) {
    std::string v;
    for (char c : s) v += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "auto") out = HddController::Auto;
    else if (v == "smk" || v == "smk512") out = HddController::Smk;
    else if (v == "samara" || v == "самара" || v == "Самара") out = HddController::Samara;
    else return false;
    return true;
}

bool Board::powerOn(const Setup& s, const std::string& romDir) {
    setMachine(s.machine);
    if (s.ay >= 0) setAy(s.ay != 0);
    if (s.ay2 >= 0) setAy2(s.ay2 != 0);
    if (s.covox >= 0) setCovox(s.covox != 0);
    setMenestrel(s.menestrel);
    setMenestrelFive(s.menestrelFive);
    setMstd(s.mstd);
    setArbitration(s.arb037);
    setCpuPhase(s.cpuPhase);
    setScanlineRender(s.scanline >= 0 ? s.scanline > 0 : bk11());
    setGigaScreen(s.gigascreen);
    setSmk512(s.smk);                                // при AZ лишь запомнится до снятия платы
    if (!s.diskRom.empty()) setDiskRom(s.diskRom);
    setHddController(s.hddCtl);
    mouse_.setEnabled(s.mouse);
    bool ok = loadRoms(romDir);
    if (s.az) {
        std::string err;
        if (!setAzbk(true, s.azCfg, &err)) {
            std::fprintf(stderr, "AZБК: %s\n", err.c_str());
            ok = false;
        }
    } else {
        setAzbk(false);
    }
    reset();
    return ok;
}

bool Board::bootMedia(const Media& m, std::string& err) {
    if (!m.tape.empty()) {
        std::string why;
        if (!insertTape(m.tape, why)) { err = "кассета не вставлена: " + why; return false; }
        tape_.setRemote(m.tapeRemote, totalTicks_);
        if (m.tapePlay) tape_.play(totalTicks_);
    }
    if (!m.disk.empty() || !m.diskB.empty()) {
        ensureMonitorBooted();
        if (!m.diskB.empty() && !attachDisk(1, m.diskB, !m.diskRw, m.diskSides)) {
            err = "не удалось вставить образ " + m.diskB;
            return false;
        }
        if (!m.disk.empty()) {
            if (!attachDisk(0, m.disk, !m.diskRw, m.diskSides)) {
                err = "не удалось вставить образ " + m.disk;
                return false;
            }
            bootFromDisk();
        }
    }
    if (!m.hdd.empty() || !m.hddB.empty()) {
        std::string why;
        if ((!m.hddB.empty() && !attachHdd(1, m.hddB, !m.hddRw, &why))
            || (!m.hdd.empty() && !attachHdd(0, m.hdd, !m.hddRw, &why))) {
            err = "винчестер не подключён: " + why;
            return false;
        }
        if (!bootFromHdd())
            err = "винчестер подключён, но прошивка контроллера не перехватывает пуск "
                  "(--disk-rom?) — загрузки с него не будет";
    }
    return true;
}

bool Board::bootFromHdd() {
    if (!ide_.any() || !diskOn_ || !kngmd_.romLoaded()) return false;
    if (samara_) {
        // Автозагрузчик ПЗУ «Самары» (0160000) сам сначала пробует винчестер. На БК-0010
        // его, как и с дискетой, зовут из поднятого монитора; БОС 11М зовёт его сам.
        if (!bk11()) { reset(); ensureMonitorBooted(); }
        return bootFromDisk();
    }
    if (!smkOn_ || !kngmd_.romStart()) return false;
    reset();
    return true;
}

void Board::smkStartMode() {
    if (bk11() && !smkFirmware()) smk_.setMode(Smk512::STD11, 0);
}

void Board::setSmk512(bool on) {
    if (azOn_) { smkBeforeAz_ = on; return; }       // СМК эмулирует сама плата; вернётся без неё
    if (on == smkOn_) return;
    smkOn_ = on;
    if (on) { smk_.powerOn(); smkStartMode(); } else smk_.release();
    syncSmk11();
    updateMpi();
}

bool Board::setAzbk(bool on, const Azbk::Config& cfg, std::string* err) {
    // Негодная карта — отказ до любых изменений: машина остаётся, как была.
    if (on && !Azbk::usable(cfg, err)) return false;
    if (on) {
        if (!azOn_) {
            smkBeforeAz_ = smkOn_;
            setSmk512(false);
            diskOn_ = false;                     // КНГМД и НЖМД — с шины (дискеты остаются в приводах)
        }
        azOn_ = true;
        if (az_.powerOn(cfg, bk11(), cpuFreqHz_, err)) {
            azResetPending_ = azIrqPending_ = false;
            az_.setLiveRender(azLive_);
            mem_.setBasicOff(true);
            sound_.setAzbk(true);
            setAy(true); setAy2(true);
            updateMpi();
            return true;
        }
        az_.release();
    } else if (!azOn_) {
        return true;
    } else {
        az_.release();
    }
    // Плату вынули (или она не включилась): вернуть СМК и контроллер НГМД, как были без неё.
    azOn_ = false;
    azResetPending_ = azIrqPending_ = false;
    ay_.setYm(true); ay2_.setYm(true);               // без платы — YM2149, как было
    mem_.setBasicOff(false);
    sound_.setAzbk(false);
    syncSound();                                     // второй AY — снова с первого обращения
    setSmk512(smkBeforeAz_);
    bool floppy = false;
    for (int d = 0; d < Fdd::DRIVES; ++d) floppy |= kngmd_.fdd().attached(d);
    if (floppy || (bk11() && smkOn_)) controllerOn();
    updateMpi();
    return !on;
}

bool Board::setAzUnit(int unit, const std::string& host) {
    if (unit < 0 || unit > 31) return false;
    az_.setUnit(unit, host);
    return true;
}

// ---- Save / restore state ---------------------------------------------------
//
// Два формата — по машине. Раскладка у каждого своя, куски общие:
//   «BK10ST1» (БК-0010): магия, ОЗУ 0..077777, ЦП и устройства, [джойстик/клавиша,
//     фаза 037], [СМК], [фаза шины], [BKX1];
//   «BK11ST1» (БК-0011М): магия, 128 Кбайт ОЗУ, ЦП и устройства, джойстик/клавиша,
//     фаза 037, m11[8] = {память 0177716, лента 0177716, 0177662, полутакт CLKIN, AY вкл,
//     адрес AY, МСТД, 2AY}, регистры AY, фаза шины, [СМК], [регистры AY2], [BKX1].
// В квадратных скобках — хвосты, которых в старых снимках нет: их читаем по длине, магия
// прежняя. Новые поля — только в конец BKX1 (saveStateExt).
namespace {
constexpr char kMagic[8]   = {'B','K','1','0','S','T','1','\0'};
constexpr char kMagic11[8] = {'B','K','1','1','S','T','1','\0'};
constexpr size_t kCpuDevBytes = (8 + 1 + 7) * sizeof(uint16_t);    // R0–R7, PSW, dev[7]
constexpr size_t kStateBase = 8 + ADDR_RAM_END + kCpuDevBytes;     // старейший снимок БК-0010

void put(std::vector<uint8_t>& out, const void* p, size_t n) {
    const uint8_t* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
}
}

// get() — обязательное поле (длину проверил вызывающий), opt() — хвост, которого может не быть.
struct Board::SnapReader {
    const std::vector<uint8_t>& in;
    size_t off = 8;                                    // за магией
    void get(void* p, size_t n) { std::memcpy(p, in.data() + off, n); off += n; }
    bool opt(void* p, size_t n) {
        if (off + n > in.size()) return false;
        get(p, n);
        return true;
    }
};

void Board::saveCpuDev(std::vector<uint8_t>& out) const {
    put(out, cpu_.r, 8 * sizeof(uint16_t));
    put(out, &cpu_.psw, sizeof(uint16_t));
    const uint16_t dev[7] = {scroll_, kbdStatus_, kbdData_, timerLimit_, timerCount_, timerCsr_, speaker_};
    put(out, dev, sizeof dev);
    const uint16_t ext[2] = {joystick_, static_cast<uint16_t>(keyHeld_ ? 1 : 0)};
    put(out, ext, sizeof ext);
    const uint32_t v037 = vp037_.pack();               // фаза развёртки: где стоял луч
    put(out, &v037, sizeof v037);
}

void Board::loadCpuDev(SnapReader& r) {
    r.get(cpu_.r, 8 * sizeof(uint16_t));
    r.get(&cpu_.psw, sizeof(uint16_t));
    uint16_t dev[7];
    r.get(dev, sizeof dev);
    uint16_t ext[2] = {0, 0};                          // нет хвоста — ввод отпущен
    r.opt(ext, sizeof ext);
    uint32_t v037 = 0;
    if (r.opt(&v037, sizeof v037)) vp037_.unpack(v037);
    scroll_ = dev[0]; kbdStatus_ = dev[1]; kbdData_ = dev[2];
    timerLimit_ = dev[3]; timerCount_ = dev[4];
    timerCsr_ = static_cast<uint8_t>(dev[5]);
    speaker_ = static_cast<uint8_t>(dev[6]);
    joystick_ = ext[0];
    keyHeld_  = ext[1] != 0;
}

// Блок СМК-512: конфигурация всегда, ДОЗУ — только если плата установлена.
void Board::saveSmk(std::vector<uint8_t>& out) const {
    const uint16_t smk[4] = {static_cast<uint16_t>(smkOn_ ? 1 : 0),
                             static_cast<uint16_t>(smk_.mode()),
                             static_cast<uint16_t>(smk_.page()),
                             static_cast<uint16_t>(smk_.armed() ? 1 : 0)};
    put(out, smk, sizeof smk);
    if (smkOn_) put(out, smk_.ram().data(), Smk512::RAM_BYTES);
}

void Board::loadSmk(SnapReader& r) {
    uint16_t smk[4] = {0, 0, 0, 0};
    r.opt(smk, sizeof smk);                            // нет блока — снимок без платы
    setSmk512(smk[0] != 0);                            // сначала плата, потом её состояние
    if (!smkOn_) return;
    smk_.setMode(static_cast<Smk512::Mode>(smk[1] & 7), smk[2]);
    if (smk[3]) smk_.writeCtrl(Smk512::STROBE);        // строб был взведён
    r.opt(smk_.ram().data(), Smk512::RAM_BYTES);
}

// Фаза цепочки шины: где стоит окно 037 относительно счёта тактов и хвост предыдущей
// команды — иначе прогоны из одного снимка расходятся по тактам. busFrac_ БК-0010
// кратен 3 U и пишется в четвертях такта, как до перехода на U.
void Board::saveBus(std::vector<uint8_t>& out) const {
    const uint16_t bus[4] = {static_cast<uint16_t>((totalTicks_ + busSkew_) % busPeriodTicks()),
                             static_cast<uint16_t>(bk11() ? busFrac_ : busFrac_ / 3),
                             static_cast<uint16_t>(prevTeDram_),
                             static_cast<uint16_t>(prevTeFast_)};
    put(out, bus, sizeof bus);
}

void Board::loadBus(SnapReader& r) {
    uint16_t bus[4] = {0, 0, 0, 0};
    const bool has = r.opt(bus, sizeof bus);
    busFrac_ = bk11() ? bus[1] % 12 : (bus[1] & 3) * 3;
    prevTeDram_ = bus[2]; prevTeFast_ = bus[3];
    const uint64_t per = static_cast<uint64_t>(busPeriodTicks());
    busSkew_ = has ? static_cast<int>((bus[0] + per - totalTicks_ % per) % per) : 0;
}

// Общий конец загрузки: таймер считает от «сейчас», ЦП не стоит, растр — по скроллу.
// Остальное, если есть, поправит хвост BKX1.
void Board::finishLoad(const std::vector<uint8_t>& in, size_t off) {
    keyIntPending_ = false; keyIntDeferAt_ = 0; keyBitAt_ = 0;
    timerPeriod_ = timerPeriodFor(timerCsr_);
    timerStart_ = totalTicks_;
    cpu_.clearHalt(); cpu_.clearWait();
    screen_.setScroll(scroll_);
    rasterScroll_ = scroll_; scrollLatched_ = true;
    giga_.reset();                                     // прежние кадры — от другого состояния
    vp037_.setM256(scroll_ & 01000);                   // фаза выровняется на следующем кадре
    loadStateExt(in, off);
}

void Board::saveStateMem(std::vector<uint8_t>& out) const {
    out.clear();
    if (bk11()) { saveState11(out); return; }
    out.reserve(kStateBase + 64 + (smkOn_ ? Smk512::RAM_BYTES : 0));
    put(out, kMagic, 8);
    put(out, mem_.raw(), ADDR_RAM_END);                // ПЗУ выше 0100000 не меняется
    saveCpuDev(out);
    saveSmk(out);
    saveBus(out);
    saveStateExt(out);
}

bool Board::loadStateMem(const std::vector<uint8_t>& in) {
    if (in.size() >= 8 && std::memcmp(in.data(), kMagic11, 8) == 0) return loadState11(in);
    if (in.size() < kStateBase || std::memcmp(in.data(), kMagic, 8) != 0) return false;
    if (bk11()) setMachine(Machine::Bk0010);           // снимок другой машины
    SnapReader r{in};
    r.get(mem_.raw(), ADDR_RAM_END);
    loadCpuDev(r);
    loadSmk(r);
    loadBus(r);
    finishLoad(in, r.off);
    return true;
}

void Board::saveState11(std::vector<uint8_t>& out) const {
    out.reserve(8 + Memory::RAM11_BYTES + 256 + (smkOn_ ? Smk512::RAM_BYTES : 0));
    put(out, kMagic11, 8);
    put(out, mem_.ram11(), Memory::RAM11_BYTES);
    saveCpuDev(out);
    const uint16_t m11[8] = {mem_.pageMap(), reg716tap_, reg662_, static_cast<uint16_t>(vpHalf_),
                             static_cast<uint16_t>(ayOn_ ? 1 : 0), ay_.address(),
                             static_cast<uint16_t>(mem_.mstd() ? 1 : 0),
                             static_cast<uint16_t>((ay2Seen_ ? 1 : 0) | (aySel_ << 1) | (tsChip_ << 3)
                                                   | (ay2_.address() << 8))};
    put(out, m11, sizeof m11);
    put(out, ay_.regs(), 16);
    saveBus(out);
    saveSmk(out);
    put(out, ay2_.regs(), 16);   // второй AY (раньше хвоста не было — тогда он молчит)
    saveStateExt(out);
}

bool Board::loadState11(const std::vector<uint8_t>& in) {
    const size_t need = 8 + Memory::RAM11_BYTES + kCpuDevBytes + 2 * 2 + 4 + 8 * 2 + 16 + 4 * 2;
    if (in.size() < need) return false;
    if (!bk11()) setMachine(Machine::Bk0011m);         // снимок другой машины: ПЗУ и карта 11М
    SnapReader r{in};
    r.get(mem_.ram11(), Memory::RAM11_BYTES);
    loadCpuDev(r);
    uint16_t m11[8];
    uint8_t ayRegs[16];
    r.get(m11, sizeof m11);
    r.get(ayRegs, sizeof ayRegs);
    loadBus(r);
    loadSmk(r);
    uint8_t ay2Regs[16] = {0};
    const bool hasAy2 = r.opt(ay2Regs, sizeof ay2Regs);
    ay2Seen_ = hasAy2 && (m11[7] & 1);
    aySel_ = hasAy2 ? static_cast<uint8_t>((m11[7] >> 1) & 3) : 1;
    tsChip_ = hasAy2 ? static_cast<uint8_t>((m11[7] >> 3) & 1) : 0;
    ay2_.reset();
    for (int i = 0; i < 16; ++i) ay2_.writeReg(static_cast<uint8_t>(i), ay2Regs[i]);
    ay2_.writeAddress(static_cast<uint8_t>((m11[7] >> 8) & 017));
    mem_.setMstd(m11[6] != 0);
    mem_.setPageMap(m11[0]);
    reg716tap_ = m11[1];
    reg662_ = m11[2];
    vpHalf_ = m11[3] & 1;
    apply662();
    setAy(m11[4] != 0);
    ay_.reset();
    for (int i = 0; i < 16; ++i) ay_.writeReg(static_cast<uint8_t>(i), ayRegs[i]);
    ay_.writeAddress(static_cast<uint8_t>(m11[5]));
    finishLoad(in, r.off);
    return true;
}

// Хвост «BKX1»: метка, длина, поля по порядку. Старые снимки его не имеют (тогда всё
// это — как после включения), а старые версии эмулятора его просто не дочитывают.
namespace {
constexpr char kExtTag[4] = {'B', 'K', 'X', '1'};
constexpr char kAzTag[4]  = {'A', 'Z', 'B', '1'};
enum : uint16_t {
    EXT_AY = 1, EXT_AY2 = 2, EXT_COVOX = 4, EXT_AY2_SEEN = 010, EXT_SYS_WRITE = 020,
    EXT_IRQ_FRAME = 040, EXT_STOP = 0100, EXT_BUS_ERROR = 0200, EXT_KEY_IRQ = 0400,
    EXT_COVOX_STEREO = 01000,
};
}

void Board::saveStateExt(std::vector<uint8_t>& out) const {
    std::vector<uint8_t> p;
    auto put = [&](const void* v, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(v);
        p.insert(p.end(), b, b + n);
    };
    auto put8 = [&](unsigned v) { p.push_back(static_cast<uint8_t>(v)); };
    const uint16_t flags = (ayOn_ ? EXT_AY : 0) | (ay2On_ ? EXT_AY2 : 0) | (covoxOn_ ? EXT_COVOX : 0)
        | (ay2Seen_ ? EXT_AY2_SEEN : 0) | (sysWriteFlag_ ? EXT_SYS_WRITE : 0)
        | (irqFramePending_ ? EXT_IRQ_FRAME : 0) | (stopPending_ ? EXT_STOP : 0)
        | (busErrorPending_ ? EXT_BUS_ERROR : 0) | (keyIntPending_ ? EXT_KEY_IRQ : 0)
        | (covoxStereo_ ? EXT_COVOX_STEREO : 0);
    const uint16_t w[6] = {flags, portOut_, keyIntVec_, cpuMode_, aySel_, tsChip_};
    put(w, sizeof w);
    put(ay_.regs(), 16);  put8(ay_.address());
    put(ay2_.regs(), 16); put8(ay2_.address());
    put8(covoxHist_); put8(covoxN_); put8(covoxL_); put8(covoxH_); put8(static_cast<unsigned>(covoxMode_));
    // Моменты событий — относительно текущего такта: счёт тактов в снимок не входит.
    const uint64_t t[3] = {kbdReadyClearAt_ ? kbdReadyClearAt_ - totalTicks_ : 0,
                           keyIntDeferAt_ > totalTicks_ ? keyIntDeferAt_ - totalTicks_ : 0,
                           totalTicks_ - timerStart_};
    put(t, sizeof t);
    tape_.saveState(p, totalTicks_);      // позиция ленты, кнопки, двигатель (кассета — нет)
    // Набор ПЗУ семейства БК-0010 (ПЗУ в снимок не входит): 1 — блок МСТД, 2 — БК-0010.
    put8((mem_.mstd() ? 1 : 0) | (machine_ == Machine::Bk0010Focal ? 2 : 0));
    // Остаток задержки разряда 6 0177716 после нажатия (0 — бит уже установился).
    const uint64_t keyBit = keyBitAt_ > totalTicks_ ? keyBitAt_ - totalTicks_ : 0;
    put(&keyBit, sizeof keyBit);
    // «Менестрель»: 1 — вставлен, 2 — режим «5»; затем таймеры.
    put8((menOn_ ? 1 : 0) | (menestrel_.five() ? 2 : 0));
    if (menOn_) menestrel_.save(p);
    auto tail = [&](const char* tag, const std::vector<uint8_t>& body) {
        const uint32_t len = static_cast<uint32_t>(body.size());
        out.insert(out.end(), tag, tag + 4);
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(&len), reinterpret_cast<const uint8_t*>(&len) + 4);
        out.insert(out.end(), body.begin(), body.end());
    };
    tail(kExtTag, p);
    if (!azOn_) return;
    // «AZB1» — отдельный хвост за BKX1, чтобы новые поля BKX1 не зависели от платы:
    // что на экране, отложенные запросы, СМК до AZ, затем всё состояние платы.
    p.clear();
    put8(azVga_ ? 1 : 0);
    put8((azIrqPending_ ? 1 : 0) | (azResetPending_ ? 2 : 0));
    put8(smkBeforeAz_ ? 1 : 0);
    az_.saveState(p);
    tail(kAzTag, p);
}

void Board::loadStateExt(const std::vector<uint8_t>& in, size_t off) {
    // Хвосты по меткам: BKX1 (может не быть), за ним AZB1 (нет — платы в снимке нет).
    auto tail = [&](const char* tag, size_t& at, size_t& end) {
        uint32_t len = 0;
        if (in.size() < at + 8 || std::memcmp(in.data() + at, tag, 4) != 0) return false;
        std::memcpy(&len, in.data() + at + 4, 4);
        at += 8;
        end = std::min(in.size(), at + len);
        return true;
    };
    size_t end = 0;
    if (tail(kExtTag, off, end)) {
        loadBkx1(in, off, end);
        off = end;
    }
    size_t azEnd = 0;
    if (!tail(kAzTag, off, azEnd)) { if (azOn_) setAzbk(false); return; }
    loadAzTail(in, off, azEnd);
}

void Board::loadAzTail(const std::vector<uint8_t>& in, size_t off, size_t end) {
    if (end < off + 3) { if (azOn_) setAzbk(false); return; }
    const uint8_t vga = in[off], pend = in[off + 1], smkBefore = in[off + 2];
    off += 3;
    if (!azOn_) {
        // Плату вставляем без включения питания: память и регистры придут из снимка.
        setSmk512(false);
        diskOn_ = false;
        azOn_ = true;
        mem_.setBasicOff(true);
        sound_.setAzbk(true);
        az_.setLiveRender(azLive_);
        updateMpi();
    }
    smkBeforeAz_ = smkBefore & 1;
    const uint8_t* q = in.data() + off;
    if (!az_.loadState(q, in.data() + end) || !az_.on()) {
        std::fprintf(stderr, "AZБК: снимок платы повреждён — плата снята\n");
        az_.release();
        setAzbk(false);
        return;
    }
    azVga_ = vga != 0;
    azIrqPending_ = pend & 1; azResetPending_ = pend & 2;
    updateMpi();                                     // доработка монитора — из снимка
    // BKX1 читался раньше этого хвоста: второй AY под платой — в миксе, а отсчёт
    // легаси-Covox живёт в регистрах платы, канал «Мультизвука» молчит.
    syncSound();
    sound_.setCovoxLevel(0.0);
}

void Board::loadBkx1(const std::vector<uint8_t>& in, size_t off, size_t end) {
    auto get = [&](void* v, size_t n) {
        if (off + n > end) { std::memset(v, 0, n); return false; }
        std::memcpy(v, in.data() + off, n); off += n; return true;
    };
    uint16_t w[6];
    uint8_t ay[17], ay2[17], cv[5];
    uint64_t t[3];
    if (!get(w, sizeof w) || !get(ay, 17) || !get(ay2, 17) || !get(cv, 5) || !get(t, sizeof t)) return;
    setAy(w[0] & EXT_AY);
    setAy2(w[0] & EXT_AY2);
    setCovox(w[0] & EXT_COVOX);
    portOut_ = w[1]; keyIntVec_ = w[2]; cpuMode_ = w[3] & 7;
    sysWriteFlag_ = w[0] & EXT_SYS_WRITE;
    irqFramePending_ = w[0] & EXT_IRQ_FRAME;
    stopPending_ = w[0] & EXT_STOP;
    busErrorPending_ = w[0] & EXT_BUS_ERROR;
    keyIntPending_ = w[0] & EXT_KEY_IRQ;
    ay_.reset(); ay2_.reset();
    for (int r = 0; r < 16; ++r) { ay_.writeReg(static_cast<uint8_t>(r), ay[r]); ay2_.writeReg(static_cast<uint8_t>(r), ay2[r]); }
    ay_.writeAddress(ay[16]); ay2_.writeAddress(ay2[16]);
    aySel_ = static_cast<uint8_t>(w[4] & 3); tsChip_ = static_cast<uint8_t>(w[5] & 1);
    ay2Seen_ = ay2On_ && (w[0] & EXT_AY2_SEEN);
    syncSound();
    covoxHist_ = cv[0]; covoxN_ = cv[1]; covoxL_ = cv[2]; covoxH_ = cv[3];
    covoxMode_ = cv[4] <= static_cast<uint8_t>(CovoxMode::Active) ? static_cast<CovoxMode>(cv[4]) : CovoxMode::Idle;
    covoxStereo_ = w[0] & EXT_COVOX_STEREO;
    if (covoxOn_ && covoxMode_ == CovoxMode::Active) {
        const double l = (covoxL_ - 128.0) / 128.0;
        sound_.setCovoxLevel(l, covoxStereo_ ? (covoxH_ - 128.0) / 128.0 : l);
    } else {
        sound_.setCovoxLevel(0.0);
    }
    kbdReadyClearAt_ = t[0] ? totalTicks_ + t[0] : 0;
    keyIntDeferAt_ = totalTicks_ + t[1];
    timerStart_ = totalTicks_ - t[2];   // по модулю 2^64: timerCheck считает разность
    uint8_t ts[Tape::STATE_SIZE];
    if (get(ts, sizeof ts)) tape_.loadState(ts, sizeof ts, totalTicks_);
    uint8_t var = 0;
    if (get(&var, 1) && !bk11()) {
        // Только ПЗУ: звук, плата и прочее уже пришли из снимка (setMachine их бы сбросил).
        const Machine want = (var & 2) ? Machine::Bk0010Focal : Machine::Bk0010;
        if (want != machine_ || bool(var & 1) != mem_.mstd()) {
            machine_ = want;
            mem_.setMstd(var & 1);
            if (!romDir_.empty()) loadRoms(romDir_);
        }
    }
    uint64_t keyBit = 0;
    if (get(&keyBit, sizeof keyBit)) keyBitAt_ = totalTicks_ + keyBit;
    uint8_t men = 0;
    get(&men, 1);                            // нет поля — старый снимок, «Менестреля» нет
    setMenestrel(men & 1);
    setMenestrelFive(men & 2);
    uint8_t ms[Menestrel::STATE_SIZE];
    if ((men & 1) && get(ms, sizeof ms)) menestrel_.load(ms);
}

bool Board::saveState(const std::string& path) {
    std::vector<uint8_t> buf;
    saveStateMem(buf);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(buf.data(), 1, buf.size(), f) == buf.size();
    std::fclose(f);
    return ok;
}

bool Board::loadState(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> buf;
    uint8_t chunk[65536];
    size_t got;
    while ((got = std::fread(chunk, 1, sizeof chunk, f)) > 0) buf.insert(buf.end(), chunk, chunk + got);
    std::fclose(f);
    return loadStateMem(buf);
}

// Простой по WAIT: время идёт кусками без команд. Флаг ожидания НЕ снимаем — его
// снимает Cpu::interrupt(), и только там PC переставляется за команду WAIT. Если
// сбросить флаг здесь, пришедшее следующим кадром прерывание вернётся по RTI на тот
// же WAIT, и программа зависнет. Куски не перелетают границу кадра: её прерывание
// будит процессор вовремя.
template <class Target>
Board::RunStop Board::runLoop(int maxTicks, bool frames, Target target, int& done) {
    done = 0;
    auto nextFrame = [&] { if (frames && totalTicks_ >= frameEnd_) { endFrame(); beginFrame(); } };
    if (frames && totalTicks_ >= frameEnd_) beginFrame();
    while (done < maxTicks) {
        // МК платы AZБК грузится с сетевыми дисками: БК держится в сбросе, время идёт.
        if (azOn_ && az_.holdCpu()) {
            int chunk = std::min(maxTicks - done, 64);
            if (frames && frameEnd_ > totalTicks_)
                chunk = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(chunk), frameEnd_ - totalTicks_));
            advanceDevices(chunk);
            done += chunk;
            nextFrame();
            continue;
        }
        if (cpu_.halted()) return RunStop::Halt;
        done += stepCore();
        nextFrame();
        if (target()) return RunStop::Target;
        if (breakHit_ || breakAt(cpu_.pc())) { breakHit_ = true; return RunStop::Break; }
        while (cpu_.waiting() && done < maxTicks) {
            int chunk = std::min(maxTicks - done, 64);
            if (frames && frameEnd_ > totalTicks_)
                chunk = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(chunk), frameEnd_ - totalTicks_));
            done += idleTicks(chunk);
            nextFrame();
        }
    }
    return RunStop::Budget;
}

int Board::runTicks(int ticks) {
    int done = 0;
    runLoop(ticks, false, [] { return false; }, done);
    screen_.setScroll(scroll_);
    return done;
}

// Прогон отладчика обязан продолжать выдавать кадровые прерывания (11М, AZБК): подпрограмма,
// которая ждёт кадра (или стоит на WAIT), иначе не дождётся никогда, и «шаг с
// обходом»/«до адреса» просто упрётся в лимит тактов.
bool Board::runUntil(uint16_t addr, int maxTicks) {
    int done = 0;
    const RunStop r = runLoop(maxTicks, true, [&] { return cpu_.pc() == addr; }, done);
    screen_.setScroll(scroll_);
    return r == RunStop::Target || r == RunStop::Break;
}

Board::StepOut Board::stepOut(int maxTicks) {
    uint16_t level = cpu_.sp();          // SP, выше которого поднимает только возврат
    bool returned = false;               // возврат был, но следом принято прерывание
    uint16_t retPc = 0, retSp = 0;
    int done = 0;
    const RunStop r = runLoop(maxTicks, true, [&] {
        if (!returned) {
            if (instrEndSp_ <= level) return false;
            const InstrInfo in = instrInfo(mem_, curInstrPc_);
            if (instrEndPc_ == static_cast<uint16_t>(curInstrPc_ + 2 * in.words)) {
                level = instrEndSp_;     // сняли со стека сохранённое — кадр всё тот же
                return false;
            }
            returned = true;
            retPc = instrEndPc_;
            retSp = instrEndSp_;
        }
        return cpu_.pc() == retPc && cpu_.sp() == retSp;
    }, done);
    screen_.setScroll(scroll_);
    switch (r) {
    case RunStop::Target: return StepOut::Returned;
    case RunStop::Break:  return StepOut::Break;
    case RunStop::Halt:   return StepOut::Halt;
    default:              return StepOut::Budget;
    }
}

void Board::runFrame() {
    beginFrame();                           // граница кадра: растр, ресинк 037, IRQ
    if (totalTicks_ < frameEnd_) runTicks(static_cast<int>(frameEnd_ - totalTicks_));
    endFrame();
}

void Board::runFrameSlice(int slice, int nslices) {
    if (nslices < 1) nslices = 1;
    if (slice <= 0) { beginFrame(); sliceIdle_ = false; }   // верх кадра (прерывание)
    if (!sliceIdle_) {
        // Каждый слайс доходит до своей доли кадра по абсолютному счёту тактов, так что
        // кадр целиком — тот же поток команд, что и runFrame().
        const uint64_t T = static_cast<uint64_t>(ticksPerFrame());
        const uint64_t target = frameEnd_ - T + T * static_cast<uint64_t>(slice + 1) / static_cast<uint64_t>(nslices);
        if (totalTicks_ < target) {
            const int want = static_cast<int>(target - totalTicks_);
            const int ran = runTicks(want);
            // A short run means the CPU halted or a breakpoint stopped it;
            // it stays idle for the rest of the frame, so skip the later slices.
            if (ran < want) sliceIdle_ = true;
        }
    }
    if (slice >= nslices - 1) endFrame();
}

void Board::pressKey(uint16_t bkCode) {
    // Real BK-0010 (контроллер ВП1-014, как в референсном bk/tty.c tty_keyevent):
    // новое нажатие ВСЕГДА перезаписывает регистр кода, даже если предыдущий код
    // не был прочитан — флаг готовности лишь отмечает «код поступал с последнего
    // чтения». Отбрасывание нового кода при занятом регистре — неверно: игры вроде
    // PITON читают 0177662 только пока клавиша физически нажата (бит 6 0177716), а
    // LAND — только по событию нажатия; обе получали бы код ПРЕДЫДУЩЕЙ клавиши.
    // АР2+ЛАТ на AZБК переключает старый экран БК между 512 и 256 точками (GID CatchAr2Lat).
    if (azOn_ && bkCode == 0217) az_.ar2Lat();
    kbdData_ = bkCode & 0177;                 // 7-bit code -> 0177662
    kbdStatus_ |= 0200;                       // set "code ready"
    kbdReadyClearAt_ = 0;                     // новый код отменяет отложенный сброс флага
    // Latch the interrupt vector: function keys / АР2 (bit 0200 set) go through
    // 0274, ordinary keys through 060. Whether the interrupt is actually delivered
    // is decided in deliverFrameInterrupts by the status bit-6 mask and the CPU
    // priority; the code is always latched so polling software can read it.
    keyIntVec_ = (bkCode & 0200) ? 0274 : Cpu::VEC_KEYBOARD;
    keyIntPending_ = true;
    // Прерывание придерживаем на четверть кадра (см. keyIntDeferAt_ и разбор в
    // tryDeliverInterrupts): опрашивающая игра должна успеть прочитать код.
    keyIntDeferAt_ = totalTicks_ + keyIrqDelayTicks();
}

uint64_t Board::keyIrqDelayTicks() const { return static_cast<uint64_t>(ticksPerFrame() / 4); }

// Разряд 6 0177716 — это RP1 (вывод 20 ВП1-014) через К561ПУ4 (D2.5) на шину: конденсатор
// гашения дребезга нажатия заряжается, 014 по своему порогу выдаёт готовность и IRQ, КМОП-буфер
// с порогом около Uпит/2 срабатывает позже. Замер Blaire Cas на БК-0011М (2026-11-25): бит
// гаснет через ~186 тиков таймера /128 (5,95 мс) после прерывания. Тот же зазор — на всех
// машинах (номиналы RC по схемам у них разные, но замера нет).
uint64_t Board::keyBitDelayTicks() const {
    const int gapUs = 5952;
    return keyIrqDelayTicks() + static_cast<uint64_t>(int64_t(gapUs) * cpuFreqHz_ / 1000000);
}

void Board::setKeyHeld(bool held, bool settled) {
    if (held && (settled || !keyHeld_))
        keyBitAt_ = settled ? 0 : totalTicks_ + keyBitDelayTicks();
    keyHeld_ = held;
}

// Кадровый запрос ЗАЩЁЛКИВАЕТСЯ, а не выдаётся мгновенно: если в этот момент
// у процессора закрыта маска (программа в критической секции после MTPS #340),
// прерывание должно дождаться её открытия, а не пропасть. Реальный запрос разбирается
// в tryDeliverInterrupts() после каждой команды, как это делает GID (devemu/CPU.cpp:413).
void Board::deliverFrameInterrupts() {
    // Кадровый таймер AZБК «48 Гц» идёт по кадру БК (как у GID) на обеих машинах.
    const bool az48 = azOn_ && az_.timer48();
    // БК-0010: кадрового прерывания нет. Вектор 100 у неё — прерывание от внешнего
    // устройства (контакт B1 разъёма УП, A5 МПИ), БК-docs §1.8, §5.10; у GID тоже
    // (177662out = 047400). Кадр эмулятора по-прежнему начинается на nVSYNC 037.
    if (!bk11() && !az48) return;
    // БК-0011М: бит 14 регистра 0177662 — «таймер выключен» (0 = прерывание идёт;
    // БК-docs §20.4, проверено по ПЗУ БОС .BTIM).
    if (bk11() && (reg662_ & 040000) && !az48) return;
    irqFramePending_ = true;
    const int t = tryDeliverInterrupts();
    if (t) advanceDevices(t);
}

void Board::requestIrq2() {
    irqFramePending_ = true;
    const int t = tryDeliverInterrupts();
    if (t) advanceDevices(t);
}

// Вход в прерывание: IRQ2 и СТОП — по фиксированному вектору, клавиатура — векторное
// с циклом IAKO. С моделью шины время считается по шаблону входа (Vm1Timing.h).
int Board::enterInterrupt(uint16_t vector, bool iako) {
    const bool fromWait = cpu_.waiting();
    const uint16_t pc = static_cast<uint16_t>(cpu_.pc() + (fromWait ? 2 : 0));
    nAcc_ = 0;
    const int t = cpu_.interrupt(vector);
    return arb037_ ? interruptTicks(iako, pc, 0, totalTicks_, t, fromWait) : t;
}

// Возвращает стоимость входа в прерывание в тактах (0, если ничего не выдано).
int Board::tryDeliverInterrupts() {
    if (cpu_.halted()) return 0;
    // «СТОП» разбирается ДО проверки маски: это внеприоритетное прерывание, разряды
    // приоритета его не запрещают. Идёт по вектору 4 — тому же, что HALT и зависание.
    if (stopPending_ || busErrorPending_) {
        if (stopPending_) consoleEntry();   // «СТОП» — вход в пультовый режим, как HALT
        stopPending_ = busErrorPending_ = false;
        if (mem_.peekWord(Cpu::VEC_BUS_ERROR) != 0) {
            const int t = enterInterrupt(Cpu::VEC_BUS_ERROR, false);
            trace_.profileInterrupt(cpu_.pc(), cpu_.sp());
            return t;
        }
        // Вектор не установлен — прерывать некуда, запрос просто гасим.
    }
    if (cpu_.psw & 0200) return 0; // маска закрыта — запросы остаются взведёнными

    // Защёлкнутый код клавиатуры выдаёт своё прерывание раньше кадрового — но не
    // мгновенно и не при любых условиях.
    //
    // Разряд 6 регистра 0177660 — это МАСКА: программы, опрашивающие регистр сами
    // (Digger), её ставят, и прерывать тогда нельзя — код остаётся защёлкнутым для
    // опроса. Труднее случай, когда игра прерывание РАЗРЕШАЕТ и всё равно опрашивает
    // (SOKOBAN: CLR 177660, затем TST 177660 / CMPB 177662): выдай мы IRQ сразу,
    // ISR монитора забрал бы код первым и опрос вечно видел бы «нет клавиши».
    // Поэтому свежий код придерживается до keyIntDeferAt_ — примерно четверть кадра,
    // как в референсном bk, где прерывание клавиатуры планируется отложенным
    // событием. Успели прочитать за это время — запрос снимается без прерывания.
    // Маска закрывает только вывод запроса: сам запрос ждёт, и снятие маски до
    // чтения кода выдаёт прерывание (нетлист 014, ref014_scenario.v phase 3).
    if (keyIntPending_) {
        if (!(kbdStatus_ & 0200)) {
            keyIntPending_ = false;                  // код уже прочитан — прерывать незачем
        } else if (totalTicks_ >= keyIntDeferAt_ && !(kbdStatus_ & 0100)) {
            keyIntPending_ = false;
            if (mem_.peekWord(keyIntVec_) != 0) {
                const int t = enterInterrupt(keyIntVec_, true);
                trace_.profileInterrupt(cpu_.pc(), cpu_.sp());  // ISR frame for the flame graph
                return t;
            }
        }
    }

    if (irqFramePending_ && mem_.peekWord(Cpu::VEC_IRQ2) != 0) {
        irqFramePending_ = false;
        const int t = enterInterrupt(Cpu::VEC_IRQ2, false);   // 0100: кадровое 11М, AZ, внешнее
        trace_.profileInterrupt(cpu_.pc(), cpu_.sp());
        return t;
    }
    // Контроллер AZБК: векторное прерывание (IAKO) по 0174 после долгой команды.
    if (azIrqPending_ && mem_.peekWord(0174) != 0) {
        azIrqPending_ = false;
        const int t = enterInterrupt(0174, true);
        trace_.profileInterrupt(cpu_.pc(), cpu_.sp());
        return t;
    }
    return 0;
}

int Board::stepInstruction() {
    int t = stepCore();
    screen_.setScroll(scroll_);
    return t;
}

void Board::stepOver(int maxTicks) {
    const InstrInfo in = instrInfo(mem_, cpu_.pc());
    if (in.flow == Flow::Call || in.flow == Flow::Trap) {
        runUntil(static_cast<uint16_t>(cpu_.pc() + 2 * in.words), maxTicks);
        clearBreakHit();
    } else {
        stepInstruction();
    }
}

namespace {
// Файл с кассеты «x.wav[#N]». false — не прочиталась кассета или на ней нет файла.
bool readTapeProgram(const std::string& spec, std::shared_ptr<const TapeImage>& img, int& index) {
    std::string path, err;
    int n = 0;
    if (!parseTapeSpec(spec, path, n)) return false;
    img = loadTapeImage(path, err);
    if (!img) { std::fprintf(stderr, "loadBin: %s\n", err.c_str()); return false; }
    index = n ? n - 1 : img->mainProgram();
    if (index < 0 || index >= static_cast<int>(img->files.size()) || img->files[index].data.empty()) {
        std::fprintf(stderr, "loadBin: на кассете %s нет %s\n", path.c_str(),
                     n ? ("файла " + std::to_string(n)).c_str() : "читаемых файлов");
        return false;
    }
    return true;
}

// .BIN: адрес загрузки, длина, данные. false — файла нет или он пуст. Кассета .wav —
// её программа (readTapeProgram).
bool readBin(const std::string& path, uint16_t& addr, std::vector<uint8_t>& data) {
    std::string wav;
    int n = 0;
    if (parseTapeSpec(path, wav, n)) {
        std::shared_ptr<const TapeImage> img;
        int i = 0;
        if (!readTapeProgram(path, img, i)) return false;
        addr = img->files[i].addr;
        data = img->files[i].data;
        return true;
    }
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { std::fprintf(stderr, "loadBin: cannot open '%s'\n", path.c_str()); return false; }
    uint8_t hdr[4];
    if (std::fread(hdr, 1, 4, f) != 4) { std::fclose(f); return false; }
    addr = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
    data.resize(static_cast<size_t>(hdr[2] | (hdr[3] << 8)));
    data.resize(std::fread(data.data(), 1, data.size(), f));
    std::fclose(f);
    return !data.empty();
}
}

namespace {
uint16_t binWord(const std::vector<uint8_t>& d, size_t i) {
    return 2 * i + 1 < d.size() ? static_cast<uint16_t>(d[2 * i] | (d[2 * i + 1] << 8)) : 0;
}

// Точка входа .BIN. Обычно — адрес загрузки. Но есть игры с автозапуском через
// затирание стека: монитор держит SP=01000, а его файловый EMT 36 расходует стек в
// области ниже 01000 (trap кладёт PSW+PC, дальше вложенные JSR). Такая игра грузится
// в 0760 и ЗАЛИВАЕТ весь этот «доадресный» слот [addr,01000) копиями своего
// стартового адреса — тогда финальный RTS/RTI монитора снимает со стека не адрес
// возврата, а этот адрес, и «возврат» уходит прямо в игру. Формат .BIN хранить
// стартовый адрес отдельно не умеет, а мы грузим без EMT 36, поэтому берём его сами.
// Признак — ДЛИННЫЙ ПРОГОН одинаковых слов с начала, указывающих внутрь образа:
// одиночное слово-код (BOLDER грузится в 0606, там MOV #1000,SP) от повторяющегося
// адреса-заливки (BIL: 001000 ×61, VALLEY/БАТИСКАФ ×8) так и отличаем.
uint16_t binEntry(uint16_t addr, const std::vector<uint8_t>& d) {
    if (addr >= 01000 || d.size() < 2) return addr;
    const uint16_t w = binWord(d, 0);
    const uint32_t end = static_cast<uint32_t>(addr) + d.size();
    int run = 0;
    for (uint32_t a = addr; a < 01000 && binWord(d, (a - addr) / 2) == w; a += 2) ++run;
    return (w >= addr && w < end && run >= 4) ? w : addr;
}

// Ставит ли программа вектор EMT (запись по абсолютному адресу 030). MOV #n,@#30 с n в
// ПЗУ БОС (0140000–0157777) — не свой обработчик, а восстановление вектора БОС
// (MOV #152112,@#30, затем вызовы БОС).
bool emtSetsOwnVector(const std::vector<uint8_t>& d) {
    for (size_t i = 0; i + 1 < d.size() / 2; ++i) {
        const uint16_t w = binWord(d, i);
        if ((w & 0170077) != 0010037) continue;           // MOV src,@#n
        const unsigned src = (w >> 6) & 077;
        if (binWord(d, i + 1 + (operandHasWord(src) ? 1 : 0)) != 030) continue;
        const uint16_t n = binWord(d, i + 1);
        if (src == 027 && n >= 0140000 && n < 0160000) continue;
        return true;
    }
    return false;
}

// Есть ли в начале кода, достижимого от точки входа, EMT с нечётным номером. Обход по
// переходам (instrInfo): ветвления и SOB — обе ветви, JSR — цель и продолжение, конец
// ветви — возврат, HALT, безусловный переход; недопустимый код — это данные.
bool reachableOddEmt(const std::vector<uint8_t>& d, uint16_t addr) {
    Memory m;
    for (size_t i = 0; i < d.size(); ++i) m.pokeByte(static_cast<uint16_t>(addr + i), d[i]);
    const uint32_t lo = addr, hi = addr + static_cast<uint32_t>(d.size());
    std::vector<bool> seen(d.size() / 2 + 1, false);
    std::vector<uint16_t> todo{binEntry(addr, d)};
    auto push = [&](uint32_t t) { if (t >= lo && t + 1 < hi && !(t & 1)) todo.push_back(static_cast<uint16_t>(t)); };
    // Программа для 11М зовёт БОС в самом начале (режим экрана, цвета): в выборке — на
    // 4–33-й команде обхода. Дальше обход чаще забредает в данные.
    for (int budget = 48; !todo.empty() && budget > 0; ) {
        uint16_t pc = todo.back(); todo.pop_back();
        while (pc >= lo && pc + 1u < hi && !seen[(pc - lo) / 2] && budget-- > 0) {
            seen[(pc - lo) / 2] = true;
            if (!disasm(m, pc).text.compare(0, 5, ".WORD")) break;   // недопустимый код — это данные
            const InstrInfo in = instrInfo(m, pc);
            if ((in.ir & 0177400) == 0104000) { if (in.ir & 1) return true; }   // EMT n
            else if (in.flow == Flow::Return || in.flow == Flow::Halt) break;
            if (in.hasTarget) push(in.target);
            if (in.flow == Flow::Jump) break;
            pc = static_cast<uint16_t>(pc + 2 * in.words);
        }
    }
    return false;
}
}

bool Board::binTargetsBk11(const std::string& path) {
    uint16_t addr = 0;
    std::vector<uint8_t> d;
    if (!readBin(path, addr, d)) return false;
    const size_t n = d.size() / 2;
    auto word = [&](size_t i) { return binWord(d, i); };
    int writes662 = 0, tests662 = 0, vec4 = 0;
    // Каждое слово пробуем как начало команды: данные внутри кода совпадение с
    // «запись @#177662» дают разве что случайно.
    for (size_t i = 0; i < n; ++i) {
        const uint16_t w = word(i);
        int srcAbs = -1, dstAbs = -1;            // абсолютный адрес @#n у источника / приёмника
        bool writes = false, tests = false;
        switch (w & 0070000 ? w & 0170000 : 0) {
        case 0010000: case 0110000:              // MOV, MOVB
        case 0040000: case 0140000:              // BIC, BICB
        case 0050000: case 0150000:              // BIS, BISB
        case 0060000: case 0160000:              // ADD, SUB
            writes = true; [[fallthrough]];
        case 0020000: case 0120000:              // CMP, CMPB
        case 0030000: case 0130000: {            // BIT, BITB
            tests = !writes;
            const unsigned src = (w >> 6) & 077;
            if (src == 037) srcAbs = word(i + 1);
            if ((w & 077) == 037) dstAbs = word(i + 1 + (operandHasWord(src) ? 1 : 0));
            break;
        }
        default:
            if ((w & 077) != 037) break;
            switch (w & 0177700) {
            case 0005000: case 0105000: case 0005100: case 0105100:   // CLR, COM
            case 0005200: case 0105200: case 0005300: case 0105300:   // INC, DEC
            case 0005400: case 0105400: case 0000300:                 // NEG, SWAB
                writes = true; dstAbs = word(i + 1); break;
            case 0005700: case 0105700:                               // TST
                tests = true; dstAbs = word(i + 1); break;
            }
        }
        if (writes && dstAbs >= 0 && (dstAbs | 1) == 0177663) ++writes662;
        if (writes && dstAbs == 4) ++vec4;
        if (tests && ((srcAbs | 1) == 0177663 || (dstAbs | 1) == 0177663)) ++tests662;
    }
    // Программа для БК-0010 туда не пишет вовсе. Программы для ОБЕИХ машин пишут, но
    // либо опрашивают 0177662 как регистр клавиатуры БК-0010 (CMP/BIT/TST), либо
    // пробуют запись под ловушкой — ставят вектор 4 вокруг каждой пробы. Программе
    // только для 11М ни то ни другое не нужно.
    if (writes662 > 0 && tests662 == 0 && vec4 <= 1) return true;
    // Второй признак — вызов БОС: EMT с нечётным номером (51 — режим экрана, 53 — цвета,
    // 57 — позиция курсора…). У монитора БК-0010 номера только чётные (4…50, дальше —
    // входы ПЗУ дисковода), и программа для неё нечётный EMT не выполнит. Слова вида
    // EMT часто встречаются в данных, поэтому смотрим только код, достижимый от точки
    // входа, и не смотрим вовсе, если программа ставит свой обработчик EMT (вектор 030):
    // тогда номера её собственные. Так опознаётся «bad tape» (reddie, MF2025), которая
    // палитру пишет через регистр, а экран рисует вызовами БОС.
    return emtSetsOwnVector(d) ? false : reachableOddEmt(d, addr);
}

// БОС 324: BIT #100,@#177716 / BEQ — нажата клавиша — в монитор (0140376).
static constexpr uint16_t BOS_KEY_CHECK = 0140376;

bool Board::bootBosMonitor() {
    if (!bk11()) return false;
    reset();
    setKeyHeld(true, true);               // разряд 6 0177716: клавиша держится с включения
    bool hit = false;
    for (int tries = 0; tries < 300 && !hit; ++tries) {
        runUntil(BOS_KEY_CHECK, static_cast<int>(ticksPerFrame()));
        hit = cpu_.pc() == BOS_KEY_CHECK;
    }
    if (hit) { stepInstruction(); stepInstruction(); }   // BIT и BEQ — уже в монитор
    setKeyHeld(false);
    for (int i = 0; i < kBootFrames; ++i) runFrame();    // монитор печатает «@» и ждёт
    return hit;
}

bool Board::insertTape(const std::string& path, std::string& err) {
    auto img = loadTapeImage(path, err);
    if (!img) return false;
    tape_.insert(img, totalTicks_);
    return true;
}

bool Board::inTapeDriver(uint16_t pc) const {
    if (mem_.isRam(pc)) return false;
    // Чтение ленты: монитор 116640–117460 (EMT 36), БОС 155662–156502 (.BMB10 и др.).
    return bk11() ? (pc >= 0155662 && pc < 0156504) : (pc >= 0116640 && pc < 0117462);
}

bool Board::loadBin(const std::string& path, bool run, uint16_t* outAddr, uint16_t* outLen) {
    uint16_t addr = 0, entry = 0;
    std::vector<uint8_t> data;
    std::string wav;
    int n = 0;
    if (parseTapeSpec(path, wav, n)) {
        std::shared_ptr<const TapeImage> img;
        int i = 0;
        if (!readTapeProgram(path, img, i)) return false;
        const TapeFile& f = img->files[i];
        addr = f.addr;
        data = f.data;
        if (f.kind == TapeFile::Kind::MaximTurbo) entry = f.entry;
        if (!f.crcOk())
            std::fprintf(stderr, "loadBin: файл %d кассеты %s %s\n", i + 1, wav.c_str(),
                         f.complete ? "с неверной контрольной суммой" : "оборван");
        // Кассета остаётся в магнитофоне за этим файлом. Загрузчик Maxim читает свой
        // турбо-поток сразу — для него лента идёт.
        tape_.insert(img, totalTicks_);
        tape_.seek(f.end, totalTicks_);
        if (f.maximLoader) tape_.play(totalTicks_);
    } else if (!readBin(path, addr, data)) {
        return false;
    }
    const size_t got = data.size();
    // С AZБК файл кладётся в работающую систему (так его грузит ДОС с диска AZ): через
    // окна маппера, без монитора БОС.
    if (bk11() && !azOn_) return loadBin11(addr, data, run, outAddr, outLen);
    for (size_t i = 0; i < got; ++i)
        mem_.pokeByte(static_cast<uint16_t>(addr + i), data[i]);
    if (outAddr) *outAddr = addr;
    if (outLen)  *outLen  = static_cast<uint16_t>(got);
    if (run) {
        cpu_.clearHalt();
        cpu_.clearWait();
        const uint16_t start = entry ? entry : binEntry(addr, data);
        cpu_.r[7] = start; // точка входа
        // Стек — как у пускового монитора (100260: MOV #1000,SP), откуда программу и
        // запускают. Иначе SP остаётся от того, где стоял монитор или Бейсик в момент
        // загрузки (Бейсик в ожидании держит SP=01762), и программа, не ставящая стек
        // сама, затирает свой код (45com-lo).
        cpu_.r[6] = 01000;
    }
    return true;
}

// Загрузка на БК-0011М так, как это делает монитор БОС (ПЗУ 324). Ячейка 0114 —
// копия регистра памяти (сам 0177716 только пишется): пока работает БОС, там системное
// распределение 054002; распределение пользователя монитор держит в 040402 (014400:
// окно 0 — экранная страница 5, окно 1 — страница 4), его регистры — в 040404..040424
// (R0, R1-R5, SP, PC, PSW). «L» читает файл через .BMB10 в распределение пользователя,
// «R6/1000» пишет 040420, а «адресG» — это 0141060 с адресом в R3: PC пользователя,
// вектор 4, палитра, распределение страниц и RTT. Его и выполняем, кодом самой БОС.
static constexpr uint16_t BOS_G_ADDR = 0141060;   // «адресG»: BIT #1,R3 / MOV R3,40422 …
static constexpr uint16_t BOS_USER_MAP = 040402, BOS_USER_SP = 040420;

bool Board::loadBin11(uint16_t addr, const std::vector<uint8_t>& data, bool run,
                      uint16_t* outAddr, uint16_t* outLen) {
    const bool monitor = run && bootBosMonitor();
    if (run && !monitor)
        std::fprintf(stderr, "loadBin: БОС не дошла до монитора — пуск без него\n");
    const uint16_t sysMap = mem_.pageMap();
    const uint16_t userMap = mem_.peekWord(BOS_USER_MAP);
    if (run && (userMap & 04000)) mem_.writeWord(0177716, userMap);   // разряд 11 — регистр памяти
    size_t skipped = 0;
    for (size_t i = 0; i < data.size(); ++i) {
        const uint16_t a = static_cast<uint16_t>(addr + i);
        // ПЗУ и пустые розетки .BMB10 не пишет (ошибка 3 — недопустимый диапазон).
        if (!mem_.isRam(a)) { ++skipped; continue; }
        mem_.pokeByte(a, data[i]);
    }
    if (skipped)
        std::fprintf(stderr, "loadBin: %zu байт приходятся не на ОЗУ (ПЗУ или регистры) — пропущены\n", skipped);
    if (outAddr) *outAddr = addr;
    if (outLen)  *outLen  = static_cast<uint16_t>(data.size());
    if (!run) return true;
    cpu_.clearHalt();
    cpu_.clearWait();
    if (monitor) {
        mem_.writeWord(0177716, sysMap | 04000);          // монитор работает в своей карте
        mem_.pokeWord(BOS_USER_SP, 01000);                 // R6/1000
        cpu_.r[3] = addr;                                  // адресG
        cpu_.r[7] = BOS_G_ADDR;
        if (runUntil(addr, static_cast<int>(ticksPerFrame()) * 4) && cpu_.pc() == addr) return true;
        std::fprintf(stderr, "loadBin: команда G монитора не дошла до %06o — пуск напрямую\n", addr);
    }
    if (userMap & 04000) mem_.writeWord(0177716, userMap);
    cpu_.r[6] = 01000;
    cpu_.r[7] = addr;
    return true;
}

// ---- EMT 36 (tape/disk driver) interception --------------------------------
// Serves the monitor ROM's file-I/O EMT from the host filesystem (CWD) instead
// of tape/disk. The parameter-block address is in R1; layout (bytes from base):
//   +0  COMMAND   0=STOP 1=START(motor) 2=WRITE 3=READ 4=FICT_READ
//   +1  RESPONSE  0=OK 1=INCORRECT_NAME 2=CRC_ERROR 3=STOP  (written back)
//   +2  DATA_PTR  load/save address (word)
//   +4  SIZE      byte count (word)
//   +6  NAME[16]  file name (space-padded)
//   +026 CUR_DATA_PTR / +030 CUR_SIZE / +032 CUR_NAME[16]  (found file, on read)
// Host files use the standard .BIN/tape layout: [addr_lo,addr_hi,len_lo,len_hi,data].
// BK tape names carry no extension, but the same single-file data is commonly
// stored on the host as "<name>.bin". Open the bare name first, then fall back to
// a ".bin"/".BIN" suffix so extracted game files load without renaming. (Whole-disk
// images like ".bkd" are NOT tried — they are container images, not tape files.)
static bool iequals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

static FILE* openTapeRead(const std::string& name) {
    // Fast path: the name exactly as given, plus a common host ".bin"/".BIN" suffix.
    for (const char* ext : {"", ".bin", ".BIN"})
        if (FILE* f = std::fopen((name + ext).c_str(), "rb")) return f;
    // BK хранит имена в верхнем регистре (КОИ-7), а извлечённые на хост файлы часто
    // в другом регистре (игра просит "HARD.OVL", а на диске "Hard.ovl"). Linux
    // регистрозависим — поэтому ищем в текущем каталоге совпадение имени без учёта
    // регистра (для многосерийных загрузчиков с оверлеями .ovl и т.п.).
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(".", ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string fn = entry.path().filename().string();
        if (iequals(fn, name) || iequals(fn, name + ".bin"))
            if (FILE* f = std::fopen(entry.path().string().c_str(), "rb")) return f;
    }
    return nullptr;
}

bool Board::handleEmt36() {
    enum : uint8_t { CMD_STOP = 0, CMD_START = 1, CMD_WRITE = 2, CMD_READ = 3, CMD_FICT = 4 };
    enum : uint8_t { RSP_OK = 0, RSP_BADNAME = 1, RSP_CRC = 2, RSP_STOP = 3 };

    // Вставлена дискета — файловая система у машины СВОЯ, и EMT 36 обслуживает
    // ДОС с диска (ANDOS ставит свой обработчик и отвечает через байт 0301).
    // Перехватывать вызов в этом случае нельзя: подмена «файл не найден» из
    // рабочего каталога хоста доходит до программы как успешный, но пустой
    // ответ. Так ломался onslaught.bkd: игра просит ANDOS прочитать ONSLAUG.SCR
    // по адресу 05000, затем расшифровывает загруженное (XOR ключом из вектора
    // 034) и передаёт туда управление — на нерасшифрованном мусоре ЦП улетал в
    // ПЗУ драйвера НГМД и вис в ожидании флага TR.
    if (diskOn_) return false;
    // Кассета в магнитофоне — файлы читает и пишет драйвер ПЗУ, с ленты.
    if (tape_.loaded()) return false;
    // У БОС БК-0011М своя схема EMT (ленточный драйвер — по .BLOAD), формат
    // блока параметров монитора БК-0010 к ней не относится.
    if (bk11()) return false;

    const uint16_t base = cpu_.r[1];
    const uint8_t  cmd  = mem_.peekByte(base);

    // Extract the 16-char name, trimming trailing spaces / NULs.
    char raw[17] = {0};
    for (int i = 0; i < 16; ++i) raw[i] = static_cast<char>(mem_.peekByte(base + 6 + i));
    int n = 16;
    while (n > 0 && (raw[n - 1] == ' ' || raw[n - 1] == '\0')) --n;
    std::string name(raw, raw + n);

    // Имя без каталогов: файлы — только в рабочем каталоге хоста.
    const bool badName = name.empty() || name.find('/') != std::string::npos
                         || name.find('\\') != std::string::npos;
    auto respond = [&](uint8_t code) {
        mem_.pokeByte(base + 1, code);
        if (cmd >= CMD_WRITE) {   // log actual file operations (not motor STOP/START)
            uint16_t la = mem_.peekWord(base + 2), ll = mem_.peekWord(base + 4);
            if (cmd != CMD_WRITE && code == RSP_OK) { la = mem_.peekWord(base + 026); ll = mem_.peekWord(base + 030); }
            pushCapped(emtLog_, EmtOp{cmd, code, name, la, ll, totalTicks_}, 256);
        }
        return true;
    };

    switch (cmd) {
    case CMD_STOP:
    case CMD_START:
        // Motor control has no meaning without tape — just acknowledge.
        return respond(RSP_OK);

    case CMD_WRITE: {
        if (badName) return respond(RSP_BADNAME);
        const uint16_t addr = mem_.peekWord(base + 2);
        const uint16_t len  = mem_.peekWord(base + 4);
        FILE* f = std::fopen(name.c_str(), "wb");
        if (!f) return respond(RSP_CRC);
        uint8_t hdr[4] = { static_cast<uint8_t>(addr & 0377),
                           static_cast<uint8_t>(addr >> 8),
                           static_cast<uint8_t>(len & 0377),
                           static_cast<uint8_t>(len >> 8) };
        bool ok = std::fwrite(hdr, 1, 4, f) == 4;
        for (uint16_t i = 0; ok && i < len; ++i) {
            uint8_t b = mem_.peekByte(static_cast<uint16_t>(addr + i));
            ok = std::fputc(b, f) != EOF;
        }
        std::fclose(f);
        return respond(ok ? RSP_OK : RSP_CRC);
    }

    case CMD_READ:
    case CMD_FICT: {
        if (badName) return respond(RSP_BADNAME);
        FILE* f = openTapeRead(name);   // tolerates a ".bin"/".BIN" host extension
        if (!f) return respond(RSP_BADNAME);
        uint8_t hdr[4];
        if (std::fread(hdr, 1, 4, f) != 4) { std::fclose(f); return respond(RSP_CRC); }
        const uint16_t fileAddr = hdr[0] | (hdr[1] << 8);
        const uint16_t fileLen  = hdr[2] | (hdr[3] << 8);
        // Report the found ("current") file in the block.
        mem_.pokeWord(base + 026, fileAddr);
        mem_.pokeWord(base + 030, fileLen);
        for (int i = 0; i < 16; ++i)
            mem_.pokeByte(base + 032 + i, i < n ? static_cast<uint8_t>(name[i]) : ' ');
        if (cmd == CMD_READ) {
            // Load address: honour a caller-supplied DATA_PTR, else the file's own.
            const uint16_t caller = mem_.peekWord(base + 2);
            const uint16_t load = caller ? caller : fileAddr;
            std::vector<uint8_t> data(fileLen);
            size_t got = fileLen ? std::fread(data.data(), 1, fileLen, f) : 0;
            for (size_t i = 0; i < got; ++i)
                mem_.pokeByte(static_cast<uint16_t>(load + i), data[i]);
        }
        std::fclose(f);
        return respond(RSP_OK);
    }

    default:
        // Unknown command: let the ROM handler run (safe fallback).
        return false;
    }
}

// ---- I/O register dispatch --------------------------------------------------
bool Board::ioRead(uint16_t addr, uint16_t& value) {
    const bool handled = ioReadRaw(addr, value);
    if (handled && ioLogReads_) logIo(addr, value, true, false, false);
    return handled;
}

void Board::logIo(uint16_t addr, uint16_t value, bool read, bool isByte, bool odd) {
    if (!ioLogOn_ || addr < ADDR_IO_PAGE || (ioLogFilter_ && addr != ioLogFilter_)) return;
    pushCapped(ioLog_, IoAccess{addr, value, curInstrPc_, totalTicks_, read,
                                static_cast<int16_t>(vp037_.scanline()), static_cast<uint8_t>(vp037_.lineWord()),
                                isByte, odd}, ioLogCap_);
}

bool Board::regValue(uint16_t addr, uint16_t& value) const {
    switch (addr) {
    case REG_KBD_STATUS: value = kbdStatus_; return true;
    case REG_KBD_DATA:   value = kbdData_; return true;
    case REG_SCROLL:     value = scroll_; return true;
    case REG_TIMER_LIM:  value = timerLimit_; return true;
    case REG_TIMER_CNT:
    case REG_TIMER_CSR: {
        TimerState t{timerCount_, timerCsr_, timerStart_};
        timerAdvance(t, totalTicks_);
        value = addr == REG_TIMER_CNT ? t.count : static_cast<uint16_t>(0177400 | t.csr);
        return true;
    }
    // Внутренние регистры периферийного блока самого ЦП (04-процессор, §4.3).
    // В БК не используются, но физически существуют, и читать их программа может.
    case REG_CPU_MODE:   value = 0177740 | (cpuMode_ & 7); return true;
    case REG_CPU_IVEC:   value = 0177777; return true;     // только запись; читается как все единицы
    case REG_CPU_ERROR:  value = 0177440; return true;     // флаги сбрасываются на выборке каждой команды
    case REG_PORT:       value = joystick_ | mouse_.bits(); return true;   // джойстик и мышь на парал. порту
    case REG_SYS:
        // Старший байт — адрес пуска: 0100000 у БК-0010, 0140000 (БОС) у БК-0011М
        // (БК-docs §20.3); бит 7 всегда 1 (у БК-0010 — линия ИРПС в покое). Бит 6 —
        // «нет нажатой клавиши», активный низкий: он следит за физическим нажатием (как
        // key_pressed эталонного bk), а не за флагом готовности — игра, опрашивающая
        // его, видит клавишу и после того, как ISR монитора забрал код. Бит 5 — вход с
        // ленты (магнитофон, Tape). Бит 2 — «была запись в системный регистр» (внешняя схема
        // ВР1, GID devemu/Board.cpp:1264-1268), гасится чтением.
        value = static_cast<uint16_t>((bk11() ? START_VECTOR11 : 0100000) | 0200
                                      | (keyBitLow() ? 0 : 0100) | (sysWriteFlag_ ? 004 : 0)
                                      | (tape_.level(totalTicks_) ? 040 : 0)
                                      | (azOn_ ? az_.sel1() : 0));   // плата отвечает тоже (ИЛИ)
        return true;
    default:
        return false;
    }
}

bool Board::ioReadRaw(uint16_t addr, uint16_t& value) {
    if (addr == REG_TIMER_CNT || addr == REG_TIMER_CSR) timerCheck();
    // Других регистров на странице В-В у БК нет: шина не отвечает — вектор 4
    // (tests/hw/IOPAGE.BIN на БК-0010-01 пользователя, 2026-11-20).
    if (!regValue(addr, value)) return false;
    // Побочные эффекты чтения.
    switch (addr) {
    case REG_KBD_DATA:
        // Флаг готовности (бит 7 регистра 0177660) гаснет НЕ мгновенно, а примерно
        // через 900 тактов ЦП после чтения кода — так ведёт себя ВП1-014
        // (GID: devemu/Board.cpp:1081-1084, отсчёт :1855-1857). Программа, которая
        // читает код и тут же перепроверяет готовность, на железе видит её ещё раз.
        if (!kbdReadyClearAt_) kbdReadyClearAt_ = totalTicks_ + KBD_READY_CLEAR_TICKS;
        keyIntPending_ = false;          // запрос чтение снимает сразу (нетлист 014)
        break;
    case REG_PORT:
        // Чтение приёмника у CLR/SXT/MFPS — не опрос порта: CLR @#177714 пишет отсчёт Covox.
        if (cpu_.dummyRead()) break;
        portReadAt_ = totalTicks_ + 1;   // для Covox: порт опрашивают
        mouse_.noteRead();
        break;
    case REG_SYS:
        sysWriteFlag_ = false;
        if (tape_.loaded() && !cpu_.dummyRead()) tape_.noteRead(totalTicks_, inTapeDriver(curInstrPc_));
        break;
    default: break;
    }
    return true;
}

// Уровень пьезодинамика из бит 6, 5 и 2 (маска 0144): он слышит сумму трёх бит,
// бит 6 — основной, 5 и 2 подмешиваются в тот же аналоговый узел. Складываем их в
// уровень 0..7 так же, как GID (devemu/Speaker.cpp:132-139): бит 2 переносится в
// позицию 4, потом >>4.
void Board::setSpeakerBits(uint16_t value) {
    const uint8_t was = speaker_;
    uint16_t w = value & 0144;
    if (w & 004) w |= 020;
    speaker_ = static_cast<uint8_t>((w >> 4) & 7);
    if (spkLogOn_ && was != speaker_) {          // смена уровня динамика
        pushCapped(spkLog_, SpkEdge{totalTicks_, speaker_}, spkLogCap_);
    }
}

void Board::apply662() {
    screen_.setPalette((reg662_ >> 8) & 15);
    mem_.setVideoPage((reg662_ & 0100000) ? 6 : 5);
}

std::string Board::bk11Summary() const {
    char b[160];
    const int rom = mem_.window1Rom();
    char w1[24];
    if (mem_.window1Off()) std::snprintf(w1, sizeof w1, "откл(СМК)");
    else if (rom >= 0) std::snprintf(w1, sizeof w1, "ПЗУ%d", rom);
    else std::snprintf(w1, sizeof w1, "стр%d", mem_.window1Page());
    std::snprintf(b, sizeof b, "окно0=стр%d окно1=%s пал=%d экран=стр%d таймер=%s СТОП=%s",
                  mem_.window0Page(), w1, (reg662_ >> 8) & 15, mem_.videoPage(),
                  (reg662_ & 040000) ? "выкл" : "вкл", (reg716tap_ & 010000) ? "блок" : "да");
    return b;
}

std::string Board::aySummary(int chip) const {
    const Ay8910& ay = chip ? ay2_ : ay_;
    const uint8_t* r = ay.regs();
    auto tone = [&](int c) { return r[c * 2] | ((r[c * 2 + 1] & 017) << 8); };
    auto vol = [&](int c) {
        char v[8];
        if (r[8 + c] & 020) std::snprintf(v, sizeof v, "E"); else std::snprintf(v, sizeof v, "%d", r[8 + c] & 017);
        return std::string(v);
    };
    char b[200];
    std::snprintf(b, sizeof b, "рег=%d  тон A/B/C=%d/%d/%d  громк=%s/%s/%s  смес=%03o  шум=%d  огиб=%d форма=%d",
                  ay.address(), tone(0), tone(1), tone(2), vol(0).c_str(), vol(1).c_str(), vol(2).c_str(),
                  r[7], r[6] & 037, r[11] | (r[12] << 8), r[13] & 017);
    return b;
}

void Board::setAy2(bool on) {
    ay2On_ = on;
    if (!on) { ay2Seen_ = false; aySel_ = 1; tsChip_ = 0; }
    syncSound();
}

void Board::setMenestrel(bool on) {
    if (on != menOn_) {
        menOn_ = on;
        menestrel_.reset();
        sound_.setMenestrel(on ? &menestrel_ : nullptr);
        if (covoxOn_) setCovox(true);       // Covox теряет порт (или получает назад) — с нуля
        if (focalRoms() && !romDir_.empty()) loadRoms(romDir_);
    }
}

void Board::setCovox(bool on) {
    covoxOn_ = on;
    covoxHist_ = 0; covoxN_ = 0; covoxL_ = covoxH_ = 0200; covoxStereo_ = false;
    covoxMode_ = CovoxMode::Idle;
    sound_.setCovox(on);
}

// TurboSound: слово, у которого в логическом значении (~запись) разряды 3–7 единичны, —
// выбор чипа, а не номер регистра (номера 0–17 с ним не пересекаются). Так его видит
// ПЛИС «Мультизвука».
static bool turboSelect(uint16_t value) { return (static_cast<uint16_t>(~value) & 0370) == 0370; }

// AY на порту: слово — номер регистра, байт — данные; линии инверсные, поэтому дальше
// всё в «логических» значениях l = ~value. Выбор чипа на плате с двумя AY (GID
// AYSnd.cpp, MODE_GRYPHON): в слове адреса разряд 15 = 0 выбирает первый чип, 14 = 0 —
// второй, оба нуля — оба сразу. Обычная программа для одного AY пишет `~рег` целиком,
// старший байт 0377 — ни один чип не выбран, и GID такую запись теряет; у нас она идёт
// в первый чип. Второй чип подключается к звуку, когда программа впервые выберет его
// отдельно (демо «200%»).
void Board::ayWrite(uint16_t value, uint16_t wide, bool isByte) {
    if (isByte) {
        const uint8_t d = static_cast<uint8_t>(~wide & 0377);
        if (aySel_ & 1) ay_.writeData(d);
        if (aySel_ & 2) ay2_.writeData(d);
        return;
    }
    const uint16_t l = static_cast<uint16_t>(~value);
    if (!ay2On_) { aySel_ = 1; ay_.writeAddress(static_cast<uint8_t>(l & 017)); return; }
    // TurboSound: разряд 0 выбирает чип (1 — первый).
    if (turboSelect(value)) {
        tsChip_ = (l & 1) ? 0 : 1;
        aySel_ = tsChip_ ? 2 : 1;
        if (tsChip_ && !ay2Seen_) { ay2Seen_ = true; syncSound(); }
        return;
    }
    // «Грифон»: разряды 15/14 слова (в логическом значении — единицы) выбирают чипы, оба —
    // запись в оба. Ни одного — обычная запись для одного AY: в чип, выбранный TurboSound.
    const uint16_t g = l & 0140000;
    aySel_ = g ? static_cast<uint8_t>(((g & 0100000) ? 1 : 0) | ((g & 040000) ? 2 : 0))
               : static_cast<uint8_t>(tsChip_ ? 2 : 1);
    // Подмешиваем второй чип, только когда его выбрали одного: запись «в оба» делают и
    // программы, которые пишут в порт не для AY (CSIDOS опрашивает мышь MOV #10,@#177714).
    if (aySel_ == 2 && !ay2Seen_) { ay2Seen_ = true; syncSound(); }
    const uint8_t a = static_cast<uint8_t>(l & 017);
    if (aySel_ & 1) ay_.writeAddress(a);
    if (aySel_ & 2) ay2_.writeAddress(a);
}

// Covox: ЦАП на линиях порта. Пока стоит и AY, ЦАП включается только после того, как
// по ширине последних восьми записей ясно, что это не протокол AY (слова вперемешку с
// байтами): иначе каждый выбор регистра щёлкал бы в динамике. Без AY — любая запись.
//
// Слово выбора чипа TurboSound (chipSelect) — тоже протокол AY, а не отсчёт: в историю
// его не пишем, режим остаётся прежним. Плеер для двух AY, у которого обе мелодии на
// паузе, пишет за кадр только MOV #0 / MOV #1 — через несколько кадров это выглядело
// стерео Covox, и ЦАП щёлкал в такт музыке (leCSIcon, начало части 2 и конец части 3).
// ПЛИС «Мультизвука» эти слова в историю пишет (она помнит четыре записи) и щёлкала бы
// так же, но такие программы писали под платы без Covox.
//
// С AZБК отсчёт идёт в легаси-Covox платы (Azbk::legacyCovox), моно/стерео — по 0177212.
// ПЛИС 19H15 сводит AY, Covox и пищалку в микшере, не прерывая ни один из них: запись,
// которую автоопределение сочло протоколом AY, в ЦАП не попадает, но и не глушит его —
// Covox держит последний отсчёт (до 19H15 на выходе платы был «AY, или Covox, или пищалка»).
void Board::covoxWrite(uint16_t wide, bool isByte, bool odd, bool chipSelect) {
    if (!chipSelect) {
        covoxHist_ = static_cast<uint8_t>((covoxHist_ << 1) | (isByte ? 1 : 0));
        if (covoxN_ < 8) ++covoxN_;
    }
    const uint8_t mask = static_cast<uint8_t>((1u << covoxN_) - 1);
    const uint8_t h = covoxHist_ & mask;
    auto mute = [&](CovoxMode m) {
        if (covoxMode_ == m) return;
        covoxMode_ = m;
        if (!azOn_) sound_.setCovoxLevel(0.0);
    };
    if (ayOn_ && ((h != 0 && h != mask) || covoxN_ < 4)) { mute(CovoxMode::AyMuted); return; }
    // Covox — только выход. Программа, которая в это же время читает порт, работает с
    // джойстиком или мышью (CSIDOS: MOV @#177714,R2 / CLR / MOV #10 — стробы мыши), и её
    // записи — не звук: иначе опрос трещал бы в динамике.
    if (portReadAt_ && totalTicks_ + 1 - portReadAt_ < static_cast<uint64_t>(ticksPerFrame())) {
        mute(CovoxMode::PortInput);
        return;
    }
    // Регистр порта защёлкивает слово целиком: младший байт — левый ЦАП, старший —
    // правый («Мультизвук», БК-docs §13.10). Байт по чётному адресу меняет левый, по
    // нечётному — правый.
    if (!isByte || !odd) covoxL_ = static_cast<uint8_t>(wide);
    if (!isByte || odd) covoxH_ = static_cast<uint8_t>(wide >> 8);
    covoxMode_ = CovoxMode::Active;
    if (azOn_) {
        covoxStereo_ = az_.legacyCovoxStereo();
        az_.legacyCovox(wide, isByte, odd);
        return;
    }
    // Автоопределение «Мультизвука»: идут только слова — стерео Covox (левый/правый);
    // есть байты — моно Covox, левый отсчёт в оба канала (программы для простого Covox
    // пишут байт, а в старшем байте шины у них мусор).
    covoxStereo_ = h == 0;
    const double l = (covoxL_ - 128.0) / 128.0;
    sound_.setCovoxLevel(l, covoxStereo_ ? (covoxH_ - 128.0) / 128.0 : l);
}

// addrIn при байтовой записи не выровнен: на БК-0011М нечётный байт идёт в старший
// (как у GID: `src &= 0377; if (addr & 1) src <<= 8`), на БК-0010 — как младший.
bool Board::ioWrite(uint16_t addrIn, uint16_t value, bool isByte) {
    const uint16_t addr = static_cast<uint16_t>(addrIn & ~1);
    uint16_t wide = value;                     // значение, выровненное по байту, для 11М
    if (isByte) { wide &= 0377; if (addrIn & 1) wide = static_cast<uint16_t>(wide << 8); }
    if (addr >= ADDR_IO_PAGE) ioLastWrite_[(addr - ADDR_IO_PAGE) >> 1] = value; // for the debugger
    logIo(addr, value, false, isByte, (addrIn & 1) != 0);
    switch (addr) {
    // Скролл: биты 0-7 = строка, бит 9 (01000) = полный/малый экран. Бит 8 (0400)
    // аппаратно НЕ реализован — маскируем его (как bk/tty.c: & 01377). Иначе перенос
    // из младшего байта при ADD/INC регистра (прокрутка) прополз бы в бит 9 и ложно
    // включал бы малый экран (баг в RUNING.BIN при движении вниз по лабиринту).
    case REG_SCROLL:
        rasterWrite(REG_SCROLL, static_cast<uint16_t>(value & 01377));
        return true;
    case REG_TIMER_LIM: timerLimit_ = value; return true;
    case REG_TIMER_CNT: return true;                       // counter is read-only
    case REG_TIMER_CSR: timerSetMode(value & 0377); return true;
    case REG_SYS: {
        sysWriteFlag_ = true;   // бит 2 на чтение: «была запись в системный регистр»
        if (bk11()) {
            // Два регистра по одному адресу, разводит бит 11 (БК-docs §20.3, GID
            // Board_11M.cpp:97-109): 1 — карта памяти, 0 — лента, динамик, блокировка СТОП.
            if (wide & 04000) {
                mem_.setPageMap(static_cast<uint16_t>((mem_.pageMap() & ~077433) | (wide & 077433)));
            } else {
                reg716tap_ = static_cast<uint16_t>((reg716tap_ & ~010344) | (wide & 010344));
                setSpeakerBits(reg716tap_);
                tape_.setMotor(!(wide & 0200), totalTicks_);
            }
            return true;
        }
        setSpeakerBits(value);
        tape_.setMotor(!(value & 0200), totalTicks_);   // разряд 7: 0 — двигатель включён
        return true;
    }
    case REG_CPU_MODE:
        cpuMode_ = value & 7;   // доступны по записи только разряды 0..2 (WT/ST)
        return true;
    case REG_CPU_IVEC:  return true;   // запись сохраняется в ЦП, программе не видна
    case REG_CPU_ERROR: return true;   // писать бессмысленно: биты гаснут на выборке команды
    case REG_PORT:
        // Параллельный порт — ДВА раздельных регистра: чтение отдаёт джойстик
        // (входные линии), запись защёлкивается отдельно (принтер/ковокс/AY).
        // Раньше запись просто проглатывалась, и отладчику её видно не было.
        portOut_ = value;
        mouse_.write(value);   // разряд 3 — «СБРОС» триггеров мыши
        if (ayOn_) {
            // AY-3-8910 на порту (GID devemu/Board.cpp:1184-1193, AYSnd.cpp): запись
            // словом — номер регистра, байтом — данные; линии инверсные. Байт по
            // нечётному адресу приходит в старший байт, младший тогда 0 → данные 0377.
            ayWrite(value, wide, isByte);
        }
        // «Менестрель»: запись — по фронту nWR (разряд 12). Только слова: байт данных AY
        // (старший байт 0 → nWR = 1) записал бы в таймеры номер регистра AY из прошлого
        // слова; на карте «Менестрель» стоит на месте Covox, а тот байты в стерео не берёт.
        if (menOn_ && !isByte) menestrel_.write(wide);
        if (portCovox())
            covoxWrite(wide, isByte, (addrIn & 1) != 0, ayOn_ && ay2On_ && !isByte && turboSelect(value));
        return true;
    case REG_KBD_STATUS: kbdStatus_ = (kbdStatus_ & ~0100) | (value & 0100); return true;
    case REG_KBD_DATA:
        if (bk11()) {
            // БК-0011М: регистр палитры, экранного буфера и кадрового таймера
            // (маска 0147400, GID Board_11M.cpp:191-222). Текущую строку растра
            // сначала дорисовываем старой палитрой — смена видна с места луча.
            //
            // Байтовая запись проходит (как у GID): байт по нечётному адресу 0177663 —
            // старший байт регистра. На этом стоит демо «200%» (11М + СМК-512): оно
            // включает кадровый таймер командой MOVB #14,@#177663 и без неё навсегда
            // встаёт на WAIT.
            rasterWrite(REG_KBD_DATA, static_cast<uint16_t>((reg662_ & ~0147400) | (wide & 0147400)));
            return true;
        }
        // Регистр данных клавиатуры на БК-0010 доступен ТОЛЬКО по чтению. Запись
        // не обрабатываем — она проваливается дальше по шине, и если за адресом
        // нет записываемой памяти (обычно там ПЗУ), выходит «зависание» по вектору
        // 4. Ровно так прошивка контроллера СМК отличает БК-0010 от БК-0011М, где
        // по этому адресу лежит регистр управления экраном и запись проходит: без
        // этого контроллер считает машину одиннадцатой, ставит режим Std11, и ни
        // одна система с диска не поднимается.
        return false;
    default:
        return false;   // нет регистра — зависание (IOPAGE.BIN), и на чтение, и на запись
    }
}

uint16_t Board::peekReg(uint16_t addr) const {
    if (addr == 0176560) return 0;   // ИРПС (последовательный порт) — не эмулируется
    uint16_t v;
    return regValue(addr, v) ? v : mem_.peekWord(addr);
}

uint16_t Board::peekRegWritten(uint16_t addr) const {
    return (addr >= ADDR_IO_PAGE) ? ioLastWrite_[(addr - ADDR_IO_PAGE) >> 1] : 0;
}

} // namespace bk
