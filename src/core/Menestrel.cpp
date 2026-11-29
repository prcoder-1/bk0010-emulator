#include "Menestrel.h"

#include <cmath>

namespace bk {

namespace {
// Выходная цепь платы («Мультизвук»): голоса таймера — через 18 кОм в узел (Нортон: ток
// сумма/18к, 6 кОм на сторону), узлы сторон связаны R51 = 6 кОм, через 22 мкФ — на линию
// гнезда: C5/C6 0,1 мкФ + Covox C1/C2 10 нФ, R52/R53 1,5 кОм, микшер AY. Полюс линии —
// тот же 7,5 кГц, что снят с записи для AY (Ay8910 kOutCutHz): G0 = 2π·f·C ≈ 1/190 Ом.
// Синфазная часть — с этим полюсом; разностная ещё нагружена R51 (2/6к).
constexpr double kC = 0.11e-6;
constexpr double kG0 = 2.0 * M_PI * 7500.0 * kC;
constexpr double kGd = kG0 + 2.0 / 6000.0;
constexpr double kDiffGain = kG0 / kGd;       // ≈ 0,94: перетекание через R51 ≈ −30 дБ
const double kAs = 1.0 - std::exp(-kG0 / kC / Menestrel::CLOCK_HZ);
const double kAd = 1.0 - std::exp(-kGd / kC / Menestrel::CLOCK_HZ);
}

void Pit8253::reset() {
    for (auto& c : c_) c = Ctr{};
    gate_ = false;
}

void Pit8253::control(uint8_t cw) {
    const int ch = (cw >> 6) & 3;
    if (ch == 3) return;                      // у ВИ53 нет команды обратного чтения
    Ctr& c = c_[ch];
    const uint8_t rl = (cw >> 4) & 3;
    if (!rl) return;                          // защёлка для чтения: чтения на плате нет
    c.rl = rl;
    c.bcd = cw & 1;
    c.mode = (cw >> 1) & 7;
    if (c.mode > 5) c.mode &= 3;
    c.msb = false;
    c.armed = false;
    c.load = false;
    c.out = c.mode != 0;                      // режим 0 — выход низкий до конца счёта
}

void Pit8253::loaded(Ctr& c, uint16_t v) {
    // Код 1 в режимах 2 и 3 запрещён; что делает микросхема — по опыту MAME: 2 и 0 (65536).
    if (v == 1 && c.mode == 2) v = 2;
    if (v == 1 && c.mode == 3) v = 0;
    c.cr = v;
    // Режимы 2/3: новое значение — со следующего периода, если счёт уже идёт.
    if ((c.mode == 2 || c.mode == 3) && c.armed) return;
    c.armed = true;
    c.load = true;
    if (c.mode == 0) c.out = false;
}

void Pit8253::count(int ch, uint8_t v) {
    Ctr& c = c_[ch];
    switch (c.rl) {
    case 1: loaded(c, v); break;
    case 2: loaded(c, static_cast<uint16_t>(v << 8)); break;
    case 3:
        if (c.msb) loaded(c, static_cast<uint16_t>(c.low | (v << 8)));
        else { c.low = v; if (c.mode == 0) { c.out = false; c.armed = false; } }
        c.msb = !c.msb;
        break;
    default: break;
    }
}

void Pit8253::setGate(bool g) {
    if (g == gate_) return;
    gate_ = g;
    for (auto& c : c_) {
        if (g && c.armed && (c.mode == 1 || c.mode == 2 || c.mode == 3 || c.mode == 5)) c.load = true;
        if (!g && (c.mode == 2 || c.mode == 3)) c.out = true;
    }
}

void Pit8253::clock() {
    for (auto& c : c_) {
        if (!c.armed) continue;
        const bool levelGated = c.mode == 0 || c.mode == 2 || c.mode == 3 || c.mode == 4;
        if (c.load) {
            if (levelGated && !gate_ && c.mode != 0 && c.mode != 4) continue;
            c.load = false;
            c.ce = c.mode == 3 ? (span(c.cr) + 1) / 2 : span(c.cr);
            if (c.mode == 1) c.out = false;
            if (c.mode == 3) c.out = true;
            continue;
        }
        if (levelGated && !gate_) continue;
        switch (c.mode) {
        case 0: case 1:
            if (c.ce > 1) --c.ce; else if (c.ce == 1) { c.ce = 0; c.out = true; }
            break;
        case 2:
            if (c.ce > 2) { --c.ce; c.out = true; }
            else if (c.ce == 2) { c.ce = 1; c.out = false; }
            else { c.ce = span(c.cr); c.out = true; }
            break;
        case 3:
            // Меандр: высокая половина (N+1)/2 тактов, низкая N/2 — период ровно N.
            if (--c.ce == 0) {
                c.out = !c.out;
                const uint32_t n = span(c.cr);
                c.ce = c.out ? (n + 1) / 2 : n / 2;
                if (!c.ce) c.ce = 1;
            }
            break;
        case 4: case 5:
            if (c.ce > 1) { --c.ce; c.out = true; }
            else if (c.ce == 1) { c.ce = 0; c.out = false; }
            else { c.out = true; c.armed = false; }
            break;
        default: break;
        }
    }
}

void Pit8253::save(std::vector<uint8_t>& out) const {
    for (const auto& c : c_) {
        out.push_back(c.mode); out.push_back(c.rl); out.push_back(c.low);
        out.push_back(static_cast<uint8_t>((c.msb ? 1 : 0) | (c.bcd ? 2 : 0) | (c.out ? 4 : 0)
                                           | (c.armed ? 010 : 0) | (c.load ? 020 : 0)));
        out.push_back(static_cast<uint8_t>(c.cr)); out.push_back(static_cast<uint8_t>(c.cr >> 8));
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(c.ce >> (8 * i)));
    }
    out.push_back(gate_ ? 1 : 0);
}

void Pit8253::load(const uint8_t* p) {
    for (auto& c : c_) {
        c.mode = p[0] <= 5 ? p[0] : 0; c.rl = p[1] & 3; c.low = p[2];
        c.msb = p[3] & 1; c.bcd = p[3] & 2; c.out = p[3] & 4; c.armed = p[3] & 010; c.load = p[3] & 020;
        c.cr = static_cast<uint16_t>(p[4] | (p[5] << 8));
        c.ce = static_cast<uint32_t>(p[6] | (p[7] << 8) | (p[8] << 16) | (uint32_t(p[9]) << 24));
        if (c.ce > 0x10000u) c.ce = 0x10000u;
        p += 10;
    }
    gate_ = p[0] & 1;
}

void Menestrel::save(std::vector<uint8_t>& out) const {
    l_.save(out); r_.save(out);
    out.push_back(static_cast<uint8_t>(data_)); out.push_back(static_cast<uint8_t>(data_ >> 8));
    out.push_back(static_cast<uint8_t>((wrPrev_ ? 1 : 0) | (gatePrev_ ? 2 : 0) | (out2Prev_ ? 4 : 0)));
}

void Menestrel::load(const uint8_t* p) {
    reset();
    l_.load(p); r_.load(p + Pit8253::STATE_SIZE);
    p += 2 * Pit8253::STATE_SIZE;
    data_ = static_cast<uint16_t>(p[0] | (p[1] << 8));
    wrPrev_ = p[2] & 1; gatePrev_ = p[2] & 2; out2Prev_ = p[2] & 4;
}

void Menestrel::reset() {
    l_.reset(); r_.reset();
    data_ = 0;
    wrPrev_ = true; gatePrev_ = false; irq_ = false; out2Prev_ = false;
    phase_ = 0.0; accL_ = accR_ = 0.0; accN_ = 0; lastL_ = lastR_ = 0.0;
    lpS_ = lpD_ = 0.0;
}

void Menestrel::write(uint16_t port) {
    const uint16_t v = static_cast<uint16_t>(~port);
    const bool wr = v & 010000;
    if (!wr) data_ = v;                       // пока nWR низкий — данные на шине
    else if (!wrPrev_) {                      // по фронту nWR — запись
        const uint8_t d = static_cast<uint8_t>(data_);
        const int a = (data_ >> 8) & 3;
        for (int i = 0; i < 2; ++i) {
            if (data_ & (i ? 04000 : 02000)) continue;   // nCS не выбран
            Pit8253& p = i ? r_ : l_;
            if (a == 3) p.control(d); else p.count(a, d);
        }
    }
    wrPrev_ = wr;
    const bool gate = v & 0100000;
    if (gate != gatePrev_) { gatePrev_ = gate; l_.setGate(gate); r_.setGate(gate); }
}

void Menestrel::tick() {
    // Полтакта: левый таймер по фронту, правый — по спаду (инверсный такт).
    l_.clock();
    double sl = 0, sr = 0;
    for (int i = 0; i < 3; ++i) sl += l_.out(i) ? 1.0 : 0.0;
    r_.clock();
    const bool o2 = r_.out(2);
    if (o2 && !out2Prev_) irq_ = true;
    out2Prev_ = o2;
    for (int i = 0; i < 3; ++i) if (i != 2 || !five_) sr += r_.out(i) ? 1.0 : 0.0;
    const double s = (sl + sr) / 6.0, d = (sl - sr) / 6.0;
    lpS_ += (s - lpS_) * kAs;
    lpD_ += (d * kDiffGain - lpD_) * kAd;
    accL_ += lpS_ + lpD_;
    accR_ += lpS_ - lpD_;
    ++accN_;
}

void Menestrel::advance(double dtSec) {
    phase_ += dtSec * CLOCK_HZ;
    while (phase_ >= 1.0) { phase_ -= 1.0; tick(); }
}

void Menestrel::takeSampleLR(double& left, double& right) {
    if (accN_) { lastL_ = accL_ / accN_; lastR_ = accR_ / accN_; }
    accL_ = accR_ = 0.0; accN_ = 0;
    left = lastL_; right = lastR_;
}

} // namespace bk
