#ifndef EAGLEOS_HDA_H
#define EAGLEOS_HDA_H

#include <eagleos/syscall.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct hda_diag_info {
    struct eagleos_audio_info pub;
    uint8_t  pci_bus;
    uint8_t  pci_slot;
    uint8_t  pci_func;
    uint64_t bar0_phys;
    uint8_t  iss;
    uint8_t  oss;
    uint8_t  afg_nid;
    uint8_t  spk_dac;
    uint8_t  hp_dac;
    uint8_t  dac_nsteps;
    uint32_t lpib;
    uint32_t ring_queued;
};

bool    hda_init(bool verbose);
bool    hda_is_online(void);
bool    hda_start_thread(void);
bool    hda_get_info(struct eagleos_audio_info *out);
bool    hda_get_diag(struct hda_diag_info *out);
int     hda_set_volume(const struct eagleos_audio_vol *vol);
int64_t hda_write_pcm(const void *buf, size_t count, bool nonblock);
bool    hda_can_write(void);
int     hda_drain(void);
void    hda_flush(void);

/* Pure helper exposed for kernel unit tests (maps 0..100 volume to codec amp step) */
uint8_t hda_volume_to_amp_step(uint8_t volume_pct, uint8_t nsteps);

#endif
