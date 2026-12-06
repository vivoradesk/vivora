// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "host/encode/video_encoder.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <deque>
#include <queue>

// Forward declarations — AMF loaded dynamically
namespace amf {
    class AMFFactory;
    class AMFContext;
    class AMFComponent;
    class AMFData;
    class AMFSurface;
}

namespace vivora {

using Microsoft::WRL::ComPtr;

class AmfEncoder : public IVideoEncoder {
public:
    AmfEncoder();
    ~AmfEncoder() override;

    bool init(const EncoderConfig& config, ID3D11Device* device) override;
    bool encode(ID3D11Texture2D* texture, uint64_t pts_us) override;
    bool encode_skip(ID3D11Texture2D* texture, uint64_t pts_us) override;
    bool get_packet(EncodedPacket& packet) override;
    void request_idr() override;
    int  ltr_slots() const override { return ltr_slots_; }
    void mark_ltr(int slot) override { if (slot >= 0 && slot < ltr_slots_) mark_slot_ = slot; }
    void recover_from_ltr(int slot) override { if (slot >= 0 && slot < ltr_slots_) recover_slot_ = slot; }
    void set_bitrate(uint32_t bitrate_bps) override;
    const EncoderConfig& get_config() const override { return config_; }

private:
    bool load_amf();
    bool create_encoder();
    void drain_output();
    // Applies a pending IDR / LTR request to the next input surface.
    // Returns true when the surface carries an IDR or a recovery picture,
    // i.e. something a heartbeat tick must not tag as a heartbeat.
    bool apply_picture_requests(amf::AMFSurface* surface);

    EncoderConfig config_;
    bool idr_requested_ = false;
    // VIV-119 long-term references.  0 slots = unsupported or disabled.
    int  ltr_slots_    = 0;
    int  mark_slot_    = -1;   // pending mark request for the next input
    int  recover_slot_ = -1;   // pending recovery request for the next input
    static constexpr int kLtrSlots = 2;
    // What was asked of each input still inside the encoder, oldest first.
    // AMF emits one output per input, in order (multi-slice output, the
    // exception, disables LTR), so drain_output() pops one per output.
    struct Inflight {
        int8_t mark    = -1;
        int8_t recover = -1;
        bool   special = false;   // IDR or recovery: never a heartbeat
    };
    std::deque<Inflight> inflight_;

    // AMF handles
    HMODULE amf_dll_ = nullptr;
    amf::AMFFactory* factory_ = nullptr;
    amf::AMFContext* context_ = nullptr;
    amf::AMFComponent* encoder_ = nullptr;

    // D3D11 references
    // Owned reference: the destructor asks it whether a GPU reset killed it,
    // and by then the capture that created it may have dropped its own.
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;

    // Staging texture for DXGI frames (DXGI textures lack bind flags)
    ComPtr<ID3D11Texture2D> staging_texture_;

    // Output queue
    std::queue<EncodedPacket> output_packets_;
    // Counter of skip-encoded inputs that haven't been drained yet — the
    // next `pending_skip_inputs_` outputs from drain_output() are tagged
    // as heartbeat. AMF processes inputs in order so this stays in sync
    // even when SubmitInput → QueryOutput aren't 1:1 within a single call.
    int pending_skip_inputs_ = 0;
};

} // namespace vivora

#endif // VIVORA_WINDOWS
