#include "game_manifest.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_map>

#include "util/string_util.h"
#include "util/win32_platform.h"

namespace pal {
namespace {

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr std::uint32_t rotr32(std::uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

void sha256_transform(std::array<std::uint32_t, 8>& state,
                      const std::uint8_t block[64]) {
  std::uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
           (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
           (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
           static_cast<std::uint32_t>(block[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    std::uint32_t s0 =
        rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    std::uint32_t s1 =
        rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }

  std::uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  std::uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

  for (int i = 0; i < 64; ++i) {
    std::uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    std::uint32_t ch = (e & f) ^ ((~e) & g);
    std::uint32_t temp1 = h + s1 + ch + kSha256K[i] + w[i];
    std::uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    std::uint32_t temp2 = s0 + maj;

    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

constexpr ManifestEntry kCoreManifest[] = {
    {"ABC.MKF", 1022564, "ef2920716b87b5bd0ecb184cbbcf8585512184bc0cbe4dfff07f8a4617f2af0b"},
    {"BALL.MKF", 134704, "be8e7218ee21baf64eaa90ec9f27967544a1b0136ce490604ac5f6dedb22830b"},
    {"DATA.MKF", 66418, "d9e82696a42d93f9623c63714a68a12645c7d650776eaa8510ec27b7c35e819a"},
    {"F.MKF", 186966, "6fc9a9978dd06bee8e381c80e68683b6f3033c2aa40f61eb0e1a2194fc570f65"},
    {"FBP.MKF", 1128064, "f38d0243a4f635886f27324c2a44016e7ff46db2146c853ab8edda12b8d5652c"},
    {"FIRE.MKF", 834728, "eab713c53b4236f4aeefd30239675d62e887f10bb576ce1950a5be5b0d7458dd"},
    {"GOP.MKF", 11530322, "dbb17aeb8fcef6e24232b05abb58d5e9acf06a868b73bc0dc6c9a9e955fffb9c"},
    {"M.MSG", 212668, "f6480a5095e8cc358ecb3e8329ca80996c6068c34327f2f86ec03375ad40b654"},
    {"MAP.MKF", 1532520, "a40f22319d70a97a8871dfc85494c2d28e793c1e10d752734ab8f61704355066"},
    {"MGO.MKF", 1577442, "a9f9fc0ceeccb354906a96eaf6003f9c7ece8db6789856144201d926f5ff76b1"},
    {"MIDI.MKF", 762442, "70587d762bdcea0a6e07f0f13808993045a6f382c713f0ad81793a7f6991f913"},
    {"MPU401.DRV", 2989, "c7262592950acd42db5f7336cb4ecb24c2757f6a557302895143a5018f0f67d5"},
    {"MUS.MKF", 331284, "8367c9d34331f67b20b12380e809a38d3313cae199f260d272d07fcf55e11a21"},
    {"PAT.MKF", 8488, "78b08ef4c4630b703c714da25ab6482d4524a577c56c9554a369bbf30cc67eab"},
    {"RGM.MKF", 453202, "fbeb7cbafd374af8c07088ab18996edcadd6ec52b8bb0a0af644c2cee4e26bac"},
    {"RNG.MKF", 4546074, "226a7932b94548071ecfb6274ac069f890ea347aef99c79c72b69655457310a3"},
    {"SETUP.DAT", 20, "9d71760180d2d60070b35dcf39c714ae9c056809c43202fc8e4e8a9442b0d673"},
    {"SSS.MKF", 569640, "8ebbbcfa5bdae5fe6b73752e3a6e6d3fd28d6fa857ffefcb6c8c0242eaf0252c"},
    {"VOC.MKF", 1997044, "c6e14eaaff50979df269b7d6d5f7401cb354be38e3ad737e4ca3ec473c1c5ab3"},
    {"WOR16.ASC", 5374, "17ed1353b050ea188ee02a4970e59e36dbe33ba560a4abefc62c081f6b415a8c"},
    {"WOR16.FON", 82306, "cda1bfd1b159afedbdef41af00518a38fd903c26d1d02657ea1405cfbde09857"},
    {"WORD.DAT", 5650, "856fd6649a3e5bf143af30281eb33b2c67b1f6776290ce9650b065b1f78f49bb"},
};

constexpr ManifestEntry kExeVariants[] = {
    {"PAL!.EXE", 102831, "44d1c9b15f378b29d72726b9041462a2c1070a8cf19e7c2d14b0f332e25bb932"},
    {"PALS!.EXE", 102187, "f205f224c9ea4cb22f3794abccce71fd0782d133b6ea1edca1a86be2d011343d"},
    {"PAL.EXE", 102831, "f02797b352afde77e27e979cc8bdb340d0b0a0ded523dad19a642de6a177c24d"},
    {"PALS.EXE", 102187, "5ba0b82e6eb88095a5fb443dc6c4d78f97ffc5fa11db906b8e8dd5b50f86aca0"},
};

std::string trim_line(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) {
    s.pop_back();
  }
  return s;
}

bool dir_has_pal_marker(const std::filesystem::path& dir) {
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    std::error_code sym_ec;
    if (entry.is_symlink(sym_ec) || sym_ec) {
      continue;
    }
    std::error_code reg_ec;
    if (entry.is_regular_file(reg_ec) && !reg_ec) {
      const std::string uname =
          util::ascii_upper(util::path_to_utf8(entry.path().filename()));
      if (uname == "PAL!.EXE" || uname == "PAL.EXE" || uname == "PALS!.EXE" ||
          uname == "PALS.EXE" || uname == "SSS.MKF") {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

std::string sha256_hex(std::span<const std::uint8_t> data) {
  std::array<std::uint32_t, 8> state = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };

  std::size_t offset = 0;
  while (offset + 64 <= data.size()) {
    sha256_transform(state, data.data() + offset);
    offset += 64;
  }

  std::uint8_t tail[128] = {};
  std::size_t rem = data.size() - offset;
  if (rem > 0) {
    std::copy_n(data.data() + offset, rem, tail);
  }
  tail[rem] = 0x80u;
  std::size_t pad_blocks = (rem < 56) ? 1 : 2;
  std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
  for (int i = 0; i < 8; ++i) {
    tail[pad_blocks * 64 - 1 - i] =
        static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu);
  }
  for (std::size_t b = 0; b < pad_blocks; ++b) {
    sha256_transform(state, tail + b * 64);
  }

  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (std::uint32_t word : state) {
    oss << std::setw(8) << word;
  }
  return oss.str();
}

std::span<const ManifestEntry> immutable_game_manifest() {
  return kCoreManifest;
}

std::span<const ManifestEntry> supported_exe_manifest() {
  return kExeVariants;
}

ManifestCheckResult resolve_and_verify_game_dir(
    const std::string& cli_game_dir,
    const std::filesystem::path& exe_path) {
  ManifestCheckResult res;
  std::vector<std::filesystem::path> candidates;

  if (!cli_game_dir.empty()) {
    candidates.push_back(util::utf8_to_path(cli_game_dir));
  } else {
    if (auto env_dir = win32_platform::get_env_path("PAL_GAME_DIR");
        env_dir && !env_dir->empty()) {
      candidates.push_back(std::move(*env_dir));
    }

    const std::filesystem::path effective_exe_path =
        !exe_path.empty() ? exe_path : win32_platform::get_executable_path("");
    if (!effective_exe_path.empty()) {
      std::error_code ec;
      const auto exe_dir =
          std::filesystem::weakly_canonical(effective_exe_path, ec).parent_path();
      if (!exe_dir.empty()) {
        const auto hint_file = exe_dir / "pal_game_dir.txt";
        if (std::filesystem::exists(hint_file, ec)) {
          std::ifstream ifs(hint_file);
          std::string line;
          if (std::getline(ifs, line)) {
            line = trim_line(line);
            if (!line.empty()) {
              candidates.push_back(util::utf8_to_path(line));
            }
          }
        }
        candidates.push_back(exe_dir / "PAL");
        candidates.push_back(exe_dir / "pal");
        candidates.push_back(exe_dir / "game" / "pal");
        const auto parent_dir = exe_dir.parent_path();
        if (!parent_dir.empty() && parent_dir != exe_dir) {
          candidates.push_back(parent_dir / "PAL");
          candidates.push_back(parent_dir / "pal");
          candidates.push_back(parent_dir / "game" / "pal");
        }
        if (dir_has_pal_marker(exe_dir)) {
          candidates.push_back(exe_dir);
        }
        if (!parent_dir.empty() && parent_dir != exe_dir &&
            dir_has_pal_marker(parent_dir)) {
          candidates.push_back(parent_dir);
        }
      }
    }
#ifdef _WIN32
    if (auto local_appdata = win32_platform::get_env_path("LOCALAPPDATA");
        local_appdata && !local_appdata->empty()) {
      candidates.push_back(*local_appdata / "PAL" / "game");
    }
    if (auto appdata = win32_platform::get_env_path("APPDATA");
        appdata && !appdata->empty()) {
      candidates.push_back(*appdata / "PAL" / "game");
    }
#else
    if (auto xdg = win32_platform::get_env_path("XDG_DATA_HOME");
        xdg && !xdg->empty()) {
      candidates.push_back(*xdg / "pal" / "game");
    } else if (auto home = win32_platform::get_env_path("HOME");
               home && !home->empty()) {
      candidates.push_back(*home / ".local" / "share" / "pal" / "game");
    }
#endif
    candidates.emplace_back("PAL");
    candidates.emplace_back("pal");
    candidates.emplace_back("../pal");
    if (dir_has_pal_marker(".")) {
      candidates.emplace_back(".");
    }
  }

  std::error_code ec;
  std::filesystem::path first_existing_dir;
  for (const auto& cand : candidates) {
    if (std::filesystem::is_directory(cand, ec) && !ec) {
      const auto canon = std::filesystem::weakly_canonical(cand, ec);
      if (first_existing_dir.empty()) {
        first_existing_dir = canon;
      }
      if (!cli_game_dir.empty()) {
        res.resolved_dir = canon;
        break;
      }
      if (dir_has_pal_marker(canon)) {
        res.resolved_dir = canon;
        break;
      }
    }
  }
  if (res.resolved_dir.empty() && !first_existing_dir.empty()) {
    res.resolved_dir = std::move(first_existing_dir);
  }

  if (res.resolved_dir.empty()) {
    if (!cli_game_dir.empty()) {
      res.errors.push_back("Specified --game-dir does not exist: " +
                           cli_game_dir);
    } else {
      res.errors.push_back(
          "No PAL game directory found. Pass --game-dir /path/to/pal or set PAL_GAME_DIR.");
    }
    return res;
  }

  std::unordered_map<std::string, std::filesystem::path> upper_to_path;
  for (const auto& entry :
       std::filesystem::directory_iterator(res.resolved_dir, ec)) {
    std::error_code sym_ec;
    if (entry.is_symlink(sym_ec) || sym_ec) {
      continue;
    }
    std::error_code reg_ec;
    if (entry.is_regular_file(reg_ec) && !reg_ec) {
      upper_to_path[util::ascii_upper(
          util::path_to_utf8(entry.path().filename()))] = entry.path();
    }
  }

  auto verify_entry = [&](const ManifestEntry& exp, bool allow_hash_skip) -> bool {
    auto it = upper_to_path.find(exp.filename);
    if (it == upper_to_path.end()) {
      return false;
    }
    const auto fsize = std::filesystem::file_size(it->second, ec);
    if (ec || fsize != exp.size) {
      res.errors.push_back(std::string("Size mismatch on ") + exp.filename);
      return false;
    }
    if (allow_hash_skip) {
      return true;
    }
    std::ifstream ifs(it->second, std::ios::binary);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(fsize));
    if (!ifs.read(reinterpret_cast<char*>(buf.data()),
                  static_cast<std::streamsize>(buf.size()))) {
      res.errors.push_back(std::string("Failed to read ") + exp.filename);
      return false;
    }
    if (sha256_hex(buf) != exp.sha256_hex) {
      res.errors.push_back(std::string("SHA-256 mismatch on ") + exp.filename);
      return false;
    }
    return true;
  };

  for (const auto& exp : kCoreManifest) {
    if (!upper_to_path.contains(exp.filename)) {
      res.errors.push_back(std::string("Missing required game file: ") +
                           exp.filename);
      continue;
    }
    verify_entry(exp, std::string_view(exp.filename) == "SETUP.DAT");
  }

  for (const auto& exe_ent : kExeVariants) {
    if (!upper_to_path.contains(exe_ent.filename)) {
      continue;
    }
    if (verify_entry(exe_ent, false) && res.default_exe.empty()) {
      res.default_exe = exe_ent.filename;
    }
  }
  if (res.default_exe.empty()) {
    res.errors.push_back(
        "Missing verified PAL executable (expected PAL!.EXE, PALS!.EXE, PAL.EXE, or PALS.EXE).");
  }

  res.ok = res.errors.empty();
  return res;
}

}  // namespace pal
