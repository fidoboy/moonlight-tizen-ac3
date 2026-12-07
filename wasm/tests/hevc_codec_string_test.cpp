#include "hevc_codec_string.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

static std::vector<uint8_t> FromHex(const std::string& hex) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    out.push_back(static_cast<uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
  }
  return out;
}

static bool Check(const char* name, const std::string& spsHex, const char* expected) {
  const std::vector<uint8_t> nal = FromHex(spsHex);
  std::vector<uint8_t> annexB{0, 0, 0, 1};
  annexB.insert(annexB.end(), nal.begin(), nal.end());

  std::string actual;
  if (!moonlight::hevc::ExtractHevcSpsCodecStringFromAnnexB(
        annexB.data(), annexB.size(), actual)) {
    std::cerr << name << ": SPS rejected\n";
    return false;
  }
  if (actual != expected) {
    std::cerr << name << ": expected " << expected << ", got " << actual << "\n";
    return false;
  }
  std::cout << name << ": " << actual << "\n";
  return true;
}

int main() {
  // Real SPS NAL units from Eyevinn/mp4ff hevc/sps_test.go.
  // Main 10, 960x540, Level 4.1.
  const bool main10 = Check(
    "Main10 960x540",
    "420101022000000300b0000003000003007ba0078200887db6718b92448053888892cf24a69272c9124922dc91aa48fca223ff000100016a02020201",
    "hev1.2.4.L123.B0");

  // Real HDR10 SPS NAL from the same upstream test vectors.
  const bool hdr10 = Check(
    "Main10 4K HDR",
    "420101022000000300b0000003000003009ca001e020021c4d8815ee4595602d4244024020",
    "hev1.2.4.L156.B0");

  // Real Main profile SPS with HRD timing information.
  const bool main = Check(
    "Main 4K HRD",
    "42010101400000030000030000030000030096a001e02002207c4e5ad290964b8c0404000003000400000300658017794400014fb1000004c4b3c40",
    "hev1.1.2.L150");

  return main10 && hdr10 && main ? 0 : 1;
}
