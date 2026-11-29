#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bk {

// Таймер КР580ВИ53 (i8253): три 16-разрядных счётчика, такт извне. Режимы — по MAME
// (как у GID devemu/Menestrel.cpp), упрощённо: фаза «загрузки» — один такт.
class Pit8253 {
public:
    void reset();
    void control(uint8_t cw);                 // управляющее слово (A1A0 = 3)
    void count(int ch, uint8_t v);            // запись в счётчик ch
    void setGate(bool g);                     // GATE всех трёх счётчиков (на плате общий)
    void clock();                             // один такт CLK
    bool out(int ch) const { return c_[ch].out; }
    uint8_t mode(int ch) const { return c_[ch].mode; }
    uint16_t reload(int ch) const { return c_[ch].cr; }
    bool running(int ch) const { return c_[ch].armed; }
    bool gate() const { return gate_; }
    static constexpr size_t STATE_SIZE = 3 * 10 + 1;
    void save(std::vector<uint8_t>& out) const;
    void load(const uint8_t* p);

private:
    struct Ctr {
        uint8_t mode = 0, rl = 0, low = 0;
        bool msb = false, bcd = false, out = true, armed = false, load = false;
        uint16_t cr = 0;                      // записанное значение
        uint32_t ce = 0;                      // текущий счёт
    };
    void loaded(Ctr& c, uint16_t v);
    static uint32_t span(uint16_t v) { return v ? v : 0x10000u; }
    Ctr c_[3];
    bool gate_ = false;
};

// «Менестрель»: два КР580ВИ53 на порту 0177714 (раскладка — по схеме «Мультизвука»,
// БК-docs §17.7.3; у GID — так же). Линии порта инверсные:
//   0–7 данные, 8–9 A0–A1, 10 nCS левого, 11 nCS правого, 12 nWR (запись — по фронту),
//   15 GATE всех счётчиков. Такт 1 МГц; правый таймер — от инверсного такта (сдвиг на
//   полпериода, «стерео» по РЭ). Голоса таймера смешиваются в свой канал
//   через RC-цепь платы (ФНЧ ≈7,5 кГц, перетекание через R51 ≈ −30 дБ).
class Menestrel {
public:
    static constexpr int CLOCK_HZ = 1000000;

    Menestrel() { reset(); }
    void reset();
    void write(uint16_t port);                // слово, защёлкнутое в 0177714
    // Режим «5»: выход OUT2 правого таймера уходит на ПРТ (вектор 0100), а не в звук.
    void setFive(bool on) { five_ = on; }
    bool five() const { return five_; }
    // Фронт OUT2 правого таймера с прошлого вызова (для режима «5»).
    bool takeIrq() { const bool r = irq_; irq_ = false; return r; }
    const Pit8253& pit(int i) const { return i ? r_ : l_; }

    // Состояние таймеров и защёлки порта (режим «5» — настройка, в снимок не входит).
    static constexpr size_t STATE_SIZE = 2 * Pit8253::STATE_SIZE + 3;
    void save(std::vector<uint8_t>& out) const;
    void load(const uint8_t* p);

    void advance(double dtSec);
    void takeSampleLR(double& left, double& right);   // 0..1 на канал, среднее за отсчёт

private:
    void tick();
    Pit8253 l_, r_;
    uint16_t data_ = 0;
    bool wrPrev_ = true, gatePrev_ = false, five_ = false, irq_ = false, out2Prev_ = false;
    double phase_ = 0.0;
    double accL_ = 0.0, accR_ = 0.0;
    int accN_ = 0;
    double lastL_ = 0.0, lastR_ = 0.0;
    double lpS_ = 0.0, lpD_ = 0.0;            // выходная цепь: синфазная и разностная части
};

} // namespace bk
