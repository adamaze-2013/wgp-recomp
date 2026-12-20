#include "ym2610.h"

#include "ymfm_opn.h"

namespace {

/* ymfm calls back into this for sample ROM reads, timer programming and the IRQ
   line; the timers are counted down here in input clocks. */
class wgp_ym2610 : public ymfm::ymfm_interface
{
public:
    wgp_ym2610() : chip(*this) {}

    ymfm::ym2610 chip;
    const uint8_t *rom[2] = {};
    size_t rom_size[2] = {};
    int32_t timer[2] = { -1, -1 };
    bool irq = false;

    void ymfm_set_timer(uint32_t tnum, int32_t duration_in_clocks) override
    {
        timer[tnum] = duration_in_clocks;
    }

    void ymfm_update_irq(bool asserted) override { irq = asserted; }

    uint8_t ymfm_external_read(ymfm::access_class type, uint32_t address) override
    {
        int i = type == ymfm::ACCESS_ADPCM_A ? 0 : type == ymfm::ACCESS_ADPCM_B ? 1 : -1;
        if (i < 0 || address >= rom_size[i])
            return 0;
        return rom[i][address];
    }

    void advance(int32_t clocks)
    {
        for (uint32_t t = 0; t < 2; t++) {
            if (timer[t] < 0)
                continue;
            timer[t] -= clocks;
            if (timer[t] > 0)
                continue;
            /* The engine re-arms the timer from inside the expiry callback; carry
               the overshoot into the new period. */
            int32_t overshoot = -timer[t];
            timer[t] = -1;
            m_engine->engine_timer_expired(t);
            if (timer[t] >= 0)
                timer[t] -= overshoot;
        }
    }
};

wgp_ym2610 *ym;

int16_t clamp16(int32_t v)
{
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}

} // namespace

extern "C" {

int ym_init(const uint8_t *adpcm_a, size_t adpcm_a_size, const uint8_t *adpcm_b, size_t adpcm_b_size)
{
    ym = new wgp_ym2610();
    ym->rom[0] = adpcm_a;
    ym->rom_size[0] = adpcm_a_size;
    ym->rom[1] = adpcm_b;
    ym->rom_size[1] = adpcm_b_size;
    /* Lowest fidelity runs the chip at its native 55.5 kHz output rate. */
    ym->chip.set_fidelity(ymfm::OPN_FIDELITY_MIN);
    ym->chip.reset();
    return 0;
}

void ym_shutdown(void)
{
    delete ym;
    ym = nullptr;
}

uint8_t ym_read(int offset)
{
    return ym->chip.read((uint32_t)offset & 3);
}

void ym_write(int offset, uint8_t data)
{
    ym->chip.write((uint32_t)offset & 3, data);
}

int ym_irq(void)
{
    return ym->irq;
}

void ym_advance(int clocks)
{
    ym->advance(clocks);
}

unsigned ym_sample_rate(void)
{
    return ym->chip.sample_rate(YM_CLOCK);
}

void ym_generate(int16_t *out, int n)
{
    /* Whole blocks per call: ymfm's per-call work (including the SSG resampler)
       is paid once per block instead of once per sample. */
    ymfm::ym2610::output_data o[256];
    while (n > 0) {
        int block = n < 256 ? n : 256;
        ym->chip.generate(o, (uint32_t)block);
        for (int i = 0; i < block; i++) {
            /* FM left/right plus the mono SSG (square wave) channel. */
            out[2 * i] = clamp16(o[i].data[0] + o[i].data[2]);
            out[2 * i + 1] = clamp16(o[i].data[1] + o[i].data[2]);
        }
        out += 2 * block;
        n -= block;
    }
}

} // extern "C"
