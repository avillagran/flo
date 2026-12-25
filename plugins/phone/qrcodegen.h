// Minimal, zero-dependency ISO/IEC 18004 QR Code encoder (Byte mode, ECC-M,
// Versions 1..10, up to 213 bytes). Designed for compact LAN URLs.
#pragma once

#include <string>
#include <vector>

namespace flo_phone {

// Encodes `text` as a QR code using Byte mode and Error Correction Level M.
// Returns an N x N matrix of '1' (dark module) and '0' (light module) rows,
// or an empty vector if `text` exceeds capacity (213 bytes).
std::vector<std::string> encode_qr(const std::string &text);

} // namespace flo_phone
