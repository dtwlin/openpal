#include "endings.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dos/vfs.h"
#include "dos/xms.h"
#include "util/byte_util.h"
#include "util/string_util.h"

namespace pal {
namespace {

struct Utf8Big5Entry {
  std::uint32_t codepoint;
  std::uint16_t big5;
};

// 449 verified `WOR16.ASC` (`WOR16.FON`) UTF-8 -> Big5 entries, sorted by
// Unicode codepoint for deterministic binary search across Linux & Windows.
constexpr std::array<Utf8Big5Entry, 449> kUtf8ToBig5 = {{
    {0x223Cu, 0xA1E3u}, {0x3000u, 0xA140u}, {0x3001u, 0xA142u}, {0x3002u, 0xA143u},
    {0x300Cu, 0xA175u}, {0x300Du, 0xA176u}, {0x4E00u, 0xA440u}, {0x4E09u, 0xA454u},
    {0x4E0Au, 0xA457u}, {0x4E0Bu, 0xA455u}, {0x4E0Du, 0xA4A3u}, {0x4E26u, 0xA8C3u},
    {0x4E2Bu, 0xA458u}, {0x4E2Du, 0xA4A4u}, {0x4E3Bu, 0xA544u}, {0x4E45u, 0xA45Bu},
    {0x4E4Bu, 0xA4A7u}, {0x4E58u, 0xADBCu}, {0x4E5Fu, 0xA45Du}, {0x4E86u, 0xA446u},
    {0x4E8Bu, 0xA8C6u}, {0x4E94u, 0xA4ADu}, {0x4EA4u, 0xA5E6u}, {0x4EA6u, 0xA5E7u},
    {0x4EBAu, 0xA448u}, {0x4ECAu, 0xA4B5u}, {0x4ECDu, 0xA4B4u}, {0x4ED7u, 0xA54Du},
    {0x4ED8u, 0xA549u}, {0x4ED9u, 0xA550u}, {0x4EE5u, 0xA548u}, {0x4F0Fu, 0xA5F1u},
    {0x4F11u, 0xA5F0u}, {0x4F34u, 0xA6F1u}, {0x4F46u, 0xA6FDu}, {0x4F4Fu, 0xA6EDu},
    {0x4F5Cu, 0xA740u}, {0x4F60u, 0xA741u}, {0x4F86u, 0xA8D3u}, {0x4F9Du, 0xA8CCu},
    {0x4FB6u, 0xAB51u}, {0x4FBFu, 0xAB4Bu}, {0x4FDDu, 0xAB4Fu}, {0x4FEEu, 0xADD7u},
    {0x5011u, 0xADCCu}, {0x5019u, 0xADD4u}, {0x5077u, 0xB0BDu}, {0x5080u, 0xB3C8u},
    {0x50B7u, 0xB6CBu}, {0x50BBu, 0xB6CCu}, {0x50C5u, 0xB6C8u}, {0x50CFu, 0xB9B3u},
    {0x5121u, 0xC077u}, {0x5143u, 0xA4B8u}, {0x5145u, 0xA552u}, {0x5147u, 0xA5FBu},
    {0x5148u, 0xA5FDu}, {0x5149u, 0xA5FAu}, {0x514Du, 0xA74Bu}, {0x5152u, 0xA8E0u},
    {0x5165u, 0xA44Au}, {0x5168u, 0xA5FEu}, {0x5169u, 0xA8E2u}, {0x516Du, 0xA4BBu},
    {0x5171u, 0xA640u}, {0x518Du, 0xA641u}, {0x51FAu, 0xA558u}, {0x5206u, 0xA4C0u},
    {0x521Du, 0xAAECu}, {0x5230u, 0xA8ECu}, {0x524Du, 0xAB65u}, {0x5275u, 0xB3D0u},
    {0x528Du, 0xBC43u}, {0x529Bu, 0xA44Fu}, {0x52A0u, 0xA55Bu}, {0x5316u, 0xA4C6u},
    {0x5341u, 0xA451u}, {0x5354u, 0xA8F3u}, {0x5357u, 0xAB6Eu}, {0x539Fu, 0xADECu},
    {0x53BBu, 0xA568u}, {0x53C8u, 0xA453u}, {0x53CDu, 0xA4CFu}, {0x53D7u, 0xA8FCu},
    {0x53E3u, 0xA466u}, {0x53EAu, 0xA575u}, {0x53EFu, 0xA569u}, {0x5403u, 0xA659u},
    {0x5408u, 0xA658u}, {0x540Cu, 0xA650u}, {0x5426u, 0xA75Fu}, {0x5427u, 0xA761u},
    {0x5439u, 0xA76Au}, {0x5446u, 0xA762u}, {0x5462u, 0xA94Fu}, {0x5475u, 0xA8FEu},
    {0x547Du, 0xA952u}, {0x548Cu, 0xA94Du}, {0x54B1u, 0xABA5u}, {0x54C8u, 0xABA2u},
    {0x54E5u, 0xADF4u}, {0x54FCu, 0xADF3u}, {0x555Fu, 0xB1D2u}, {0x5594u, 0xB3E1u},
    {0x559Au, 0xB3EAu}, {0x55CEu, 0xB6DCu}, {0x55EFu, 0xB6E2u}, {0x563Bu, 0xBC48u},
    {0x56CAu, 0xC56Eu}, {0x56DEu, 0xA65Eu}, {0x570Bu, 0xB0EAu}, {0x5713u, 0xB6EAu},
    {0x5718u, 0xB9CEu}, {0x5728u, 0xA662u}, {0x5730u, 0xA661u}, {0x5821u, 0xB3F9u},
    {0x5834u, 0xB3F5u}, {0x5875u, 0xB9D0u}, {0x5883u, 0xB9D2u}, {0x58C7u, 0xBEC2u},
    {0x58D3u, 0xC0A3u}, {0x58DEu, 0xC361u}, {0x591Au, 0xA668u}, {0x5927u, 0xA46Au},
    {0x5929u, 0xA4D1u}, {0x592Au, 0xA4D3u}, {0x5973u, 0xA46Bu}, {0x5974u, 0xA5A3u},
    {0x5979u, 0xA66Fu}, {0x597Du, 0xA66Eu}, {0x5982u, 0xA670u}, {0x5996u, 0xA7AFu},
    {0x5999u, 0xA7AEu}, {0x59B3u, 0xA970u}, {0x59B9u, 0xA966u}, {0x59D0u, 0xA96Au},
    {0x59D1u, 0xA968u}, {0x5A18u, 0xAE51u}, {0x5A46u, 0xB143u}, {0x5AA7u, 0xB445u},
    {0x5B50u, 0xA46Cu}, {0x5B89u, 0xA677u}, {0x5B9Au, 0xA977u}, {0x5B9Bu, 0xA97Bu},
    {0x5BAEu, 0xAE63u}, {0x5BB6u, 0xAE61u}, {0x5BBFu, 0xB14Au}, {0x5C07u, 0xB14Eu},
    {0x5C0Fu, 0xA470u}, {0x5C11u, 0xA4D6u}, {0x5C1Au, 0xA97Cu}, {0x5C31u, 0xB44Eu},
    {0x5C40u, 0xA7BDu}, {0x5C71u, 0xA473u}, {0x5CF6u, 0xAE71u}, {0x5DDEu, 0xA67Bu},
    {0x5DF1u, 0xA476u}, {0x5DF2u, 0xA477u}, {0x5E36u, 0xB161u}, {0x5E73u, 0xA5ADu},
    {0x5E74u, 0xA67Eu}, {0x5E78u, 0xA9AFu}, {0x5E9Cu, 0xA9B2u}, {0x5EA6u, 0xABD7u},
    {0x5EE2u, 0xBC6Fu}, {0x5F15u, 0xA4DEu}, {0x5F71u, 0xBC76u}, {0x5F80u, 0xA9B9u},
    {0x5F85u, 0xABDDu}, {0x5F8Cu, 0xABE1u}, {0x5F97u, 0xB16Fu}, {0x5F9Eu, 0xB171u},
    {0x5FA1u, 0xB173u}, {0x5FA9u, 0xB45Fu}, {0x5FAEu, 0xB74Cu}, {0x5FC3u, 0xA4DFu},
    {0x5FEBu, 0xA7D6u}, {0x600Eu, 0xABE7u}, {0x601Du, 0xABE4u}, {0x602Au, 0xA9C7u},
    {0x6062u, 0xABECu}, {0x6094u, 0xAEACu}, {0x60A0u, 0xB179u}, {0x60C5u, 0xB1A1u},
    {0x60DCu, 0xB1A4u}, {0x60F3u, 0xB751u}, {0x610Fu, 0xB74Eu}, {0x6162u, 0xBA43u},
    {0x6176u, 0xBC79u}, {0x61B6u, 0xBED0u}, {0x61BEu, 0xBED1u}, {0x61F7u, 0xC368u},
    {0x6210u, 0xA6A8u}, {0x6211u, 0xA7DAu}, {0x6230u, 0xBED4u}, {0x624Bu, 0xA4E2u},
    {0x627Eu, 0xA7E4u}, {0x628Au, 0xA7E2u}, {0x62DCu, 0xABF4u}, {0x62FEu, 0xAC42u},
    {0x63DAu, 0xB4ADu}, {0x64ABu, 0xBCBEu}, {0x64C7u, 0xBEDCu}, {0x64CAu, 0xC0BBu},
    {0x64CBu, 0xBED7u}, {0x6536u, 0xA6ACu}, {0x6539u, 0xA7EFu}, {0x653Eu, 0xA9F1u},
    {0x6557u, 0xB1D1u}, {0x6562u, 0xB4B1u}, {0x6563u, 0xB4B2u}, {0x6578u, 0xBCC6u},
    {0x65ACu, 0xB1D9u}, {0x65B0u, 0xB773u}, {0x65B7u, 0xC25Fu}, {0x65B9u, 0xA4E8u},
    {0x65BCu, 0xA9F3u}, {0x65BDu, 0xAC49u}, {0x65E2u, 0xAC4Au}, {0x65E5u, 0xA4E9u},
    {0x6625u, 0xAC4Bu}, {0x662Fu, 0xAC4Fu}, {0x6642u, 0xAEC9u}, {0x6696u, 0xB778u},
    {0x66ABu, 0xBCC8u}, {0x66F4u, 0xA7F3u}, {0x66FFu, 0xB4C0u}, {0x6700u, 0xB3CCu},
    {0x6708u, 0xA4EBu}, {0x6709u, 0xA6B3u}, {0x672Au, 0xA5BCu}, {0x672Cu, 0xA5BBu},
    {0x674Eu, 0xA7F5u}, {0x675Fu, 0xA7F4u}, {0x6797u, 0xAA4Cu}, {0x67D4u, 0xAC58u},
    {0x6B21u, 0xA6B8u}, {0x6B3Au, 0xB4DBu}, {0x6B61u, 0xC577u}, {0x6B63u, 0xA5BFu},
    {0x6B64u, 0xA6B9u}, {0x6B72u, 0xB7B3u}, {0x6B77u, 0xBEFAu}, {0x6B78u, 0xC26Bu},
    {0x6BBFu, 0xB7B5u}, {0x6BCFu, 0xA843u}, {0x6BD4u, 0xA4F1u}, {0x6C11u, 0xA5C1u},
    {0x6C23u, 0xAEF0u}, {0x6C34u, 0xA4F4u}, {0x6C38u, 0xA5C3u}, {0x6C5Fu, 0xA6BFu},
    {0x6C7Au, 0xA84Du}, {0x6C92u, 0xA853u}, {0x6CB3u, 0xAA65u}, {0x6CD5u, 0xAA6Bu},
    {0x6D2Au, 0xAC78u}, {0x6D3Bu, 0xACA1u}, {0x6D77u, 0xAEFCu}, {0x6D88u, 0xAEF8u},
    {0x6DAFu, 0xB250u}, {0x6DE8u, 0xB262u}, {0x6E05u, 0xB24Du}, {0x6E56u, 0xB4F2u},
    {0x6E67u, 0xB4E9u}, {0x6E9Cu, 0xB7C8u}, {0x6EABu, 0xB7C5u}, {0x6EC5u, 0xB7C0u},
    {0x6EFFu, 0xBAA1u}, {0x6F38u, 0xBAA5u}, {0x706Bu, 0xA4F5u}, {0x70BAu, 0xACB0u},
    {0x7121u, 0xB54Cu}, {0x7136u, 0xB54Du}, {0x7167u, 0xB7D3u}, {0x71C8u, 0xBF4Fu},
    {0x7239u, 0xAF52u}, {0x7247u, 0xA4F9u}, {0x7260u, 0xA865u}, {0x7269u, 0xAAABu},
    {0x7272u, 0xACB9u}, {0x72A7u, 0xC4EBu}, {0x7368u, 0xBF57u}, {0x7378u, 0xC37Eu},
    {0x73A9u, 0xAAB1u}, {0x73E0u, 0xAF5Du}, {0x7406u, 0xB27Au}, {0x74DCu, 0xA5CAu},
    {0x751Fu, 0xA5CDu}, {0x7559u, 0xAF64u}, {0x7586u, 0xC3A6u}, {0x75D5u, 0xB2AAu},
    {0x767Cu, 0xB56Fu}, {0x767Du, 0xA5D5u}, {0x767Eu, 0xA6CAu}, {0x7684u, 0xAABAu},
    {0x76DBu, 0xB2B1u}, {0x76E1u, 0xBAC9u}, {0x76F8u, 0xACDBu}, {0x770Bu, 0xACDDu},
    {0x771Fu, 0xAF75u}, {0x773Eu, 0xB2B3u}, {0x77E5u, 0xAABEu}, {0x7834u, 0xAF7Du},
    {0x78A7u, 0xBAD1u}, {0x795Eu, 0xAFABu}, {0x796Du, 0xB2BDu}, {0x798Fu, 0xBAD6u},
    {0x7A2Eu, 0xBAD8u}, {0x7A7Au, 0xAAC5u}, {0x7AEFu, 0xBADDu}, {0x7B11u, 0xAFBAu},
    {0x7B1Bu, 0xB2C3u}, {0x7B49u, 0xB5A5u}, {0x7B97u, 0xBAE2u}, {0x7BC0u, 0xB860u},
    {0x7C60u, 0xC5A2u}, {0x7D00u, 0xACF6u}, {0x7D05u, 0xACF5u}, {0x7D30u, 0xB2D3u},
    {0x7D42u, 0xB2D7u}, {0x7D50u, 0xB5B2u}, {0x7D55u, 0xB5B4u}, {0x7D66u, 0xB5B9u},
    {0x7DE3u, 0xBD74u}, {0x7E37u, 0xC15Cu}, {0x7E3Du, 0xC160u}, {0x7F3Au, 0xAFCAu},
    {0x7F69u, 0xB86Eu}, {0x7F8Eu, 0xACFCu}, {0x7FFBu, 0xC2BDu}, {0x8001u, 0xA6D1u},
    {0x8056u, 0xB874u}, {0x805Au, 0xBB45u}, {0x8072u, 0xC16Eu}, {0x807Du, 0xC5A5u},
    {0x8086u, 0xB876u}, {0x8089u, 0xA6D7u}, {0x80A9u, 0xAAD3u}, {0x80FDu, 0xAFE0u},
    {0x8108u, 0xAFDFu}, {0x81EAu, 0xA6DBu}, {0x8207u, 0xBB50u}, {0x8208u, 0xBFB3u},
    {0x821Fu, 0xA6E0u}, {0x82B1u, 0xAAE1u}, {0x82D7u, 0xAD5Du}, {0x82E5u, 0xAD59u},
    {0x8377u, 0xB2FCu}, {0x842Cu, 0xB855u}, {0x843Du, 0xB8A8u}, {0x8457u, 0xB5DBu},
    {0x84EEu, 0xBDACu}, {0x8607u, 0xC4ACu}, {0x8650u, 0xAD68u}, {0x8667u, 0xC1ABu},
    {0x87F2u, 0xC2CEu}, {0x8840u, 0xA6E5u}, {0x884Cu, 0xA6E6u}, {0x88DDu, 0xB8CBu},
    {0x88E1u, 0xB8CCu}, {0x8981u, 0xAD6Eu}, {0x898Bu, 0xA8A3u}, {0x8A00u, 0xA8A5u},
    {0x8A17u, 0xB055u}, {0x8A31u, 0xB35Cu}, {0x8A72u, 0xB8D3u}, {0x8A85u, 0xB8DDu},
    {0x8AAAu, 0xBBA1u}, {0x8AB0u, 0xBDD6u}, {0x8B1Du, 0xC1C2u}, {0x8B77u, 0xC540u},
    {0x8B93u, 0xC5FDu}, {0x8CA0u, 0xAD74u}, {0x8CCAu, 0xB8E9u}, {0x8D70u, 0xA8ABu},
    {0x8D77u, 0xB05Fu}, {0x8D95u, 0xBBB0u}, {0x8D99u, 0xBBAFu}, {0x8DB3u, 0xA8ACu},
    {0x8DDFu, 0xB8F2u}, {0x8EABu, 0xA8ADu}, {0x8F15u, 0xBBB4u}, {0x8FCEu, 0xAAEFu},
    {0x8FD4u, 0xAAF0u}, {0x9000u, 0xB068u}, {0x9001u, 0xB065u}, {0x9006u, 0xB066u},
    {0x900Du, 0xB370u}, {0x9019u, 0xB36Fu}, {0x901Eu, 0xB378u}, {0x9022u, 0xB37Bu},
    {0x904Au, 0xB943u}, {0x904Du, 0xB94Du}, {0x904Eu, 0xB94Cu}, {0x9055u, 0xB948u},
    {0x9059u, 0xBBBBu}, {0x9060u, 0xBBB7u}, {0x9075u, 0xBFEDu}, {0x9078u, 0xBFEFu},
    {0x907Au, 0xBFF2u}, {0x9084u, 0xC1D9u}, {0x90A3u, 0xA8BAu}, {0x90B5u, 0xAAF2u},
    {0x90FDu, 0xB3A3u}, {0x9192u, 0xBFF4u}, {0x91CDu, 0xADABu}, {0x91D1u, 0xAAF7u},
    {0x93AEu, 0xC2EDu}, {0x9577u, 0xAAF8u}, {0x958Bu, 0xB67Du}, {0x9593u, 0xB6A1u},
    {0x963Fu, 0xAAFCu}, {0x9644u, 0xAAFEu}, {0x966Au, 0xB3ADu}, {0x96B1u, 0xC1F4u},
    {0x96BBu, 0xB0A6u}, {0x96C6u, 0xB6B0u}, {0x96D6u, 0xC1F6u}, {0x96D9u, 0xC2F9u},
    {0x96E2u, 0xC2F7u}, {0x96F2u, 0xB6B3u}, {0x9748u, 0xC646u}, {0x975Cu, 0xC052u},
    {0x9808u, 0xB6B7u}, {0x9813u, 0xB979u}, {0x982Du, 0xC059u}, {0x984Fu, 0xC343u},
    {0x9858u, 0xC440u}, {0x9867u, 0xC555u}, {0x98A8u, 0xADB7u}, {0x98DBu, 0xADB8u},
    {0x990Au, 0xBE69u}, {0x9952u, 0xC4C7u}, {0x99ACu, 0xB0A8u}, {0x9A30u, 0xC4CBu},
    {0x9AD4u, 0xC5E9u}, {0x9B06u, 0xC350u}, {0x9B42u, 0xBBEEu}, {0x9B54u, 0xC55Du},
    {0x9CF4u, 0xBBEFu}, {0x9EBCu, 0xBBF2u}, {0x9ED1u, 0xB6C2u}, {0x9F4Au, 0xBBF4u},
    {0xFF01u, 0xA149u}, {0xFF0Cu, 0xA141u}, {0xFF0Eu, 0xA144u}, {0xFF1Au, 0xA147u},
    {0xFF1Fu, 0xA148u},
}};

// Vanilla DOS PAL `SSS.MKF` anchor addresses & verified game constants.
constexpr std::size_t kSssChunkCount = 5u;
constexpr std::size_t kSssHeaderBytes = (kSssChunkCount + 1u) * 4u;
constexpr std::uint16_t kAnchorAuntDialogStart = 0x8039u;
constexpr std::uint16_t kAnchorAuntSpeaker = 0x803Au;
constexpr std::uint16_t kAnchorAuntTurnIn = 0x803Bu;
constexpr std::uint16_t kAnchorAuntResume = 0x803Cu;
constexpr std::uint16_t kAnchorAuntSpeakerMsgId = 0x29A4u;
constexpr std::uint16_t kAnchorAuntMsgId = 0x29A5u;
constexpr std::uint16_t kAnchorAbyssHook = 0x1123u;
constexpr std::uint16_t kCanonicalFloodResume = 0x1124u;
constexpr std::uint16_t kCanonicalGalleryResume = 0x1137u;
constexpr std::uint16_t kCanonicalCreditsResume = 0x1144u;

// Verified item object IDs (`WORD.DAT`).
constexpr std::uint16_t kItemPuppetWorm = 0x0098u;   // 傀儡蟲
constexpr std::uint16_t kItemHolyPearl = 0x0104u;    // 聖靈珠
constexpr std::uint16_t kItemWindPearl = 0x0107u;    // 風靈珠
constexpr std::uint16_t kItemThunderPearl = 0x0108u; // 雷靈珠
constexpr std::uint16_t kItemWaterPearl = 0x0109u;   // 水靈珠
constexpr std::uint16_t kItemFirePearl = 0x010Au;    // 火靈珠
constexpr std::uint16_t kItemEarthPearl = 0x010Bu;   // 土靈珠
constexpr std::uint16_t kRequiredPuppetWorms = 36u;

// Verified `DATA.MKF` EnemyTeam / BattleField / Music / RNG / FBP constants.
constexpr std::uint16_t kTeamWaterBeast = 0x013Bu;       // Team 315 (八頭蛇 / 水魔獸)
constexpr std::uint16_t kBattleFieldAbyss = 0x0037u;     // Final sanctum / abyss
constexpr std::uint16_t kMusicBossFinal = 0x0012u;       // Boss climax theme
constexpr std::uint16_t kMusicEndingSad = 0x0019u;       // Ending theme (#25)
constexpr std::uint16_t kMusicSaintAunt = 0x001Cu;       // Warm reunion (#28)
constexpr std::uint16_t kMusicFairyIsland = 0x001Fu;     // Fairy Island (#31)
constexpr std::uint16_t kMusicSuzhou = 0x0052u;          // Suzhou / Yueru (#82)
constexpr std::uint16_t kMusicDali = 0x0018u;            // Dali / Miaojiang (#24)

// Verified `RGM.MKF` character portrait IDs.
constexpr std::uint16_t kFaceXiaoyaoSmile = 0x0001u;
constexpr std::uint16_t kFaceXiaoyaoDetermined = 0x0003u;
constexpr std::uint16_t kFaceXiaoyaoCheerful = 0x0006u;
constexpr std::uint16_t kFaceLingerWarm = 0x000Eu;
constexpr std::uint16_t kFaceLingerRadiant = 0x0012u;
constexpr std::uint16_t kFaceLingerPrincess = 0x0058u;
constexpr std::uint16_t kFaceYueruProud = 0x0015u;
constexpr std::uint16_t kFaceYueruWarm = 0x0017u;
constexpr std::uint16_t kFaceYueruFeisty = 0x0019u;
constexpr std::uint16_t kFaceAnuGentle = 0x001Bu;
constexpr std::uint16_t kFaceAnuGiggle = 0x001Du;
constexpr std::uint16_t kFaceAnuJoy = 0x0020u;
constexpr std::uint16_t kFaceSaintAunt = 0x0052u;

// Verified pristine epilogue scenes & EventObject IDs (`SSS.MKF` / `SAVES/49..50`).
constexpr std::uint16_t kSceneSaintAuntHouse = 173u;  // map=202
constexpr std::uint16_t kSceneFairyIsland = 16u;      // map=7 (pristine outdoor Fairy Island lotus pond)
constexpr std::uint16_t kSceneLinManor = 34u;         // map=32 (Suzhou Lin Manor courtyard)
constexpr std::uint16_t kSceneDaliShrine = 204u;      // map=176 (Nuwa Shrine terrace)

// Verified Yueru awakening `Object.item.wScriptOnEquip` addresses (for role=2).
constexpr std::array<std::uint16_t, 6> kYueruEquipScripts = {
    0x97B2u,  // 鳳凰羽毛 (Head)
    0x9814u,  // 鳳紋披風 (Cloak)
    0x97EDu,  // 天蠶寶衣 (Body)
    0x98B4u,  // 玉女劍 (Weapon)
    0x984Au,  // 魅影神靴 (Boots)
    0x9866u,  // 乾坤鏡 (Accessory)
};

// PAL script opcodes (verified against DOS `SSS.MKF`).
constexpr std::uint16_t kOpEnd = 0x0000u;
constexpr std::uint16_t kOpJump = 0x0003u;
constexpr std::uint16_t kOpCallSub = 0x0004u;
constexpr std::uint16_t kOpClearDialog = 0x0005u;
constexpr std::uint16_t kOpStartBattle = 0x0007u;
constexpr std::uint16_t kOpDelay = 0x0009u;
constexpr std::uint16_t kOpJumpIfNo = 0x000Au;
constexpr std::uint16_t kOpSetPartyDir = 0x0015u;
constexpr std::uint16_t kOpHealPartyHpMp = 0x001Du;
constexpr std::uint16_t kOpRemoveItem = 0x0020u;
constexpr std::uint16_t kOpReviveParty = 0x0022u;
constexpr std::uint16_t kOpCurePoison = 0x002Cu;
constexpr std::uint16_t kOpDialogCenter = 0x003Bu;
constexpr std::uint16_t kOpDialogUpper = 0x003Cu;
constexpr std::uint16_t kOpDialogLower = 0x003Du;
constexpr std::uint16_t kOpPlayMusic = 0x0043u;
constexpr std::uint16_t kOpSetBattleMusic = 0x0045u;
constexpr std::uint16_t kOpSetPartyPos = 0x0046u;
constexpr std::uint16_t kOpSetEventState = 0x0049u;
constexpr std::uint16_t kOpSetBattleField = 0x004Au;
constexpr std::uint16_t kOpFadeOut = 0x0050u;
constexpr std::uint16_t kOpCheckItemCount = 0x0058u;
constexpr std::uint16_t kOpChangeScene = 0x0059u;
constexpr std::uint16_t kOpSetRoleSprite = 0x0065u;
constexpr std::uint16_t kOpSetSceneScript = 0x006Du;
constexpr std::uint16_t kOpSetParty = 0x0075u;
constexpr std::uint16_t kOpFadeOutMusic = 0x0077u;
constexpr std::uint16_t kOpCheckItemEquipped = 0x0086u;
constexpr std::uint16_t kOpSetPalette = 0x008Bu;
constexpr std::uint16_t kOpWaitKeyClear = 0x008Eu;
constexpr std::uint16_t kOpShowText = 0xFFFFu;

struct ScriptInst {
  std::uint16_t op = 0u;
  std::uint16_t a = 0u;
  std::uint16_t b = 0u;
  std::uint16_t c = 0u;
};

bool decode_next_utf8(std::string_view s, std::size_t& idx,
                      std::uint32_t& out_cp) noexcept {
  if (idx >= s.size()) {
    return false;
  }
  const std::uint8_t b0 = static_cast<std::uint8_t>(s[idx]);
  if (b0 < 0x80u) {
    out_cp = b0;
    ++idx;
    return true;
  }
  if ((b0 & 0xE0u) == 0xC0u) {
    if (idx + 1u >= s.size()) return false;
    const std::uint8_t b1 = static_cast<std::uint8_t>(s[idx + 1u]);
    if ((b1 & 0xC0u) != 0x80u) return false;
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x1Fu)) << 6) | (b1 & 0x3Fu);
    if (cp < 0x80u) return false;
    out_cp = cp;
    idx += 2u;
    return true;
  }
  if ((b0 & 0xF0u) == 0xE0u) {
    if (idx + 2u >= s.size()) return false;
    const std::uint8_t b1 = static_cast<std::uint8_t>(s[idx + 1u]);
    const std::uint8_t b2 = static_cast<std::uint8_t>(s[idx + 2u]);
    if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x0Fu)) << 12) |
        ((static_cast<std::uint32_t>(b1 & 0x3Fu)) << 6) | (b2 & 0x3Fu);
    if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
    out_cp = cp;
    idx += 3u;
    return true;
  }
  if ((b0 & 0xF8u) == 0xF0u) {
    if (idx + 3u >= s.size()) return false;
    const std::uint8_t b1 = static_cast<std::uint8_t>(s[idx + 1u]);
    const std::uint8_t b2 = static_cast<std::uint8_t>(s[idx + 2u]);
    const std::uint8_t b3 = static_cast<std::uint8_t>(s[idx + 3u]);
    if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u ||
        (b3 & 0xC0u) != 0x80u) {
      return false;
    }
    const std::uint32_t cp =
        ((static_cast<std::uint32_t>(b0 & 0x07u)) << 18) |
        ((static_cast<std::uint32_t>(b1 & 0x3Fu)) << 12) |
        ((static_cast<std::uint32_t>(b2 & 0x3Fu)) << 6) | (b3 & 0x3Fu);
    if (cp < 0x10000u || cp > 0x10FFFFu) return false;
    out_cp = cp;
    idx += 4u;
    return true;
  }
  return false;
}

bool validate_wor16_asc(std::span<const std::uint8_t> wor16_asc,
                        std::string* out_error) {
  if (wor16_asc.empty()) {
    return true;
  }
  if ((wor16_asc.size() & 1u) != 0u || wor16_asc.size() < 2u) {
    if (out_error != nullptr) {
      *out_error = "WOR16.ASC font index has invalid odd byte length.";
    }
    return false;
  }
  return true;
}

std::unordered_set<std::uint16_t> build_wor16_set(
    std::span<const std::uint8_t> wor16_asc) {
  std::unordered_set<std::uint16_t> set;
  set.reserve(wor16_asc.size() / 2u);
  for (std::size_t i = 0u; i + 1u < wor16_asc.size(); i += 2u) {
    const std::uint16_t code =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(wor16_asc[i]) << 8) |
                                   static_cast<std::uint16_t>(wor16_asc[i + 1u]));
    set.insert(code);
  }
  return set;
}

bool encode_utf8_with_set(std::string_view utf8,
                          const std::unordered_set<std::uint16_t>* wor16_set,
                          std::vector<std::uint8_t>& out_big5,
                          std::string* out_error) {
  out_big5.clear();
  std::size_t idx = 0u;
  while (idx < utf8.size()) {
    std::uint32_t cp = 0u;
    if (!decode_next_utf8(utf8, idx, cp)) {
      if (out_error != nullptr) {
        *out_error = "Invalid UTF-8 byte sequence in endings dialogue text.";
      }
      return false;
    }
    if (cp < 0x80u) {
      out_big5.push_back(static_cast<std::uint8_t>(cp));
      continue;
    }
    const auto it = std::lower_bound(
        kUtf8ToBig5.begin(), kUtf8ToBig5.end(), cp,
        [](const Utf8Big5Entry& entry, std::uint32_t target) {
          return entry.codepoint < target;
        });
    if (it == kUtf8ToBig5.end() || it->codepoint != cp) {
      if (out_error != nullptr) {
        *out_error = "Unsupported non-ASCII Unicode codepoint in endings text.";
      }
      return false;
    }
    if (wor16_set != nullptr && wor16_set->find(it->big5) == wor16_set->end()) {
      if (out_error != nullptr) {
        *out_error = "Big5 glyph missing from WOR16.ASC font index.";
      }
      return false;
    }
    out_big5.push_back(static_cast<std::uint8_t>((it->big5 >> 8) & 0xFFu));
    out_big5.push_back(static_cast<std::uint8_t>(it->big5 & 0xFFu));
  }
  return true;
}

std::size_t visible_pal_dialog_bytes(std::span<const std::uint8_t> big5) noexcept {
  std::size_t visible = 0u;
  std::size_t i = 0u;
  while (i < big5.size()) {
    const std::uint8_t ch = big5[i];
    if (ch >= 0x80u && i + 1u < big5.size()) {
      visible += 2u;
      i += 2u;
      continue;
    }
    if ((ch == '$' || ch == '~') && i + 2u < big5.size()) {
      i += 3u;
      continue;
    }
    if (ch == '\'' || ch == '"' || ch == '-') {
      ++i;
      continue;
    }
    ++visible;
    ++i;
  }
  return visible;
}

class EndingsPatchBuilder {
 public:
  EndingsPatchBuilder(std::vector<ScriptInst>& scripts,
                      std::vector<std::uint32_t>& msg_offsets,
                      std::vector<std::uint8_t>& m_msg,
                      const std::unordered_set<std::uint16_t>* wor16_set)
      : scripts_(scripts),
        msg_offsets_(msg_offsets),
        m_msg_(m_msg),
        wor16_set_(wor16_set) {}

  const std::string& error() const noexcept { return error_; }

  std::uint16_t add_msg(std::string_view utf8, bool check_portrait_width = true) {
    if (!ok_) {
      return 0u;
    }
    const auto cached = msg_cache_.find(std::string(utf8));
    if (cached != msg_cache_.end()) {
      return cached->second;
    }
    std::vector<std::uint8_t> big5;
    std::string enc_err;
    if (!encode_utf8_with_set(utf8, wor16_set_, big5, &enc_err)) {
      fail(enc_err);
      return 0u;
    }
    if (check_portrait_width && visible_pal_dialog_bytes(big5) > 28u) {
      fail("Authored dialogue line exceeds 28-byte DOS PAL portrait box width.");
      return 0u;
    }
    if (msg_offsets_.empty() || msg_offsets_.size() >= 0x7FF0u) {
      fail("M.MSG message index table limit exceeded.");
      return 0u;
    }
    const std::uint16_t msg_id =
        static_cast<std::uint16_t>(msg_offsets_.size() - 1u);
    const std::uint64_t new_end =
        static_cast<std::uint64_t>(m_msg_.size()) + big5.size();
    if (new_end > std::numeric_limits<std::uint32_t>::max()) {
      fail("M.MSG size overflow.");
      return 0u;
    }
    m_msg_.insert(m_msg_.end(), big5.begin(), big5.end());
    msg_offsets_.push_back(static_cast<std::uint32_t>(m_msg_.size()));
    msg_cache_.emplace(std::string(utf8), msg_id);
    return msg_id;
  }

  std::uint16_t here() const noexcept {
    return static_cast<std::uint16_t>(scripts_.size());
  }

  void bind(std::string_view label) {
    if (!ok_) return;
    if (scripts_.size() >= 0xFFFEu) {
      fail("SSS.MKF ScriptEntry 16-bit index space exhausted.");
      return;
    }
    const std::string key(label);
    if (labels_.find(key) != labels_.end()) {
      fail("Duplicate endings script label: " + key);
      return;
    }
    labels_.emplace(key, here());
  }

  void emit(std::uint16_t op, std::uint16_t a = 0u, std::uint16_t b = 0u,
            std::uint16_t c = 0u) {
    if (!ok_) return;
    if (scripts_.size() >= 0xFFFEu) {
      fail("SSS.MKF ScriptEntry 16-bit index space exhausted.");
      return;
    }
    scripts_.push_back(ScriptInst{op, a, b, c});
  }

  void emit_jump_label(std::string_view label) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpJump, 0u, 0u, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 0u, std::string(label)});
  }

  void emit_jump_if_no(std::string_view label) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpJumpIfNo, 0u, 0u, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 0u, std::string(label)});
  }

  void emit_check_item(std::uint16_t item_id, std::uint16_t min_count,
                       std::string_view label_if_less) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpCheckItemCount, item_id, min_count, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 2u, std::string(label_if_less)});
  }

  void emit_check_item_equipped(std::uint16_t item_id,
                                std::string_view label_if_not_equipped) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpCheckItemEquipped, item_id, 0u, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 2u, std::string(label_if_not_equipped)});
  }

  void emit_check_item_or_equipped(std::uint16_t item_id, std::string_view tag,
                                   std::string_view label_if_missing) {
    // DOS PAL `0x0058` inspects `rgInventory` only (equipping an accessory
    // decrements `rgInventory` to 0 and moves it to `rgwEquipment`), so accept
    // either unequipped inventory (`0x0058`) OR equipped on an active party
    // member (`0x0086`).
    const std::string eq_lbl = "chk_eq_" + std::string(tag);
    const std::string ok_lbl = "chk_ok_" + std::string(tag);
    emit_check_item(item_id, 1u, eq_lbl);
    emit_jump_label(ok_lbl);
    bind(eq_lbl);
    emit_check_item_equipped(item_id, label_if_missing);
    bind(ok_lbl);
  }

  void emit_start_battle_label(std::uint16_t team_id,
                               std::string_view lose_label) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpStartBattle, team_id, 0u, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 1u, std::string(lose_label)});
  }

  void emit_set_scene_script_label(std::uint16_t scene_id,
                                   std::string_view on_enter_label) {
    if (!ok_) return;
    const std::size_t idx = scripts_.size();
    emit(kOpSetSceneScript, scene_id, 0u, 0u);
    if (!ok_) return;
    fixups_.push_back({idx, 1u, std::string(on_enter_label)});
  }

  void emit_full_party_recovery() {
    // DOS PAL `0x001D` skips dead (`HP == 0`) allies; revive all party members
    // (`0x0022`, matching vanilla `0x1B5B -> 0x1B5C`) and cleanse poisons
    // (`0x002C`) before restoring full HP/MP.
    emit(kOpReviveParty, 1u, 10u, 0u);
    emit(kOpCurePoison, 1u, 3u, 0u);
    emit(kOpHealPartyHpMp, 1u, 9999u, 9999u);
  }

  void emit_text(std::string_view utf8) {
    const std::uint16_t id = add_msg(utf8);
    emit(kOpShowText, id, 0u, 0u);
  }

  void emit_speech(bool upper, std::uint16_t face_id, std::string_view speaker,
                   std::initializer_list<std::string_view> lines) {
    emit(upper ? kOpDialogUpper : kOpDialogLower, face_id, 0u, 0u);
    if (!speaker.empty()) {
      emit_text(speaker);
    }
    for (std::string_view line : lines) {
      emit_text(line);
    }
    emit(kOpClearDialog, 0u, 0u, 0u);
  }

  void emit_narration(std::initializer_list<std::string_view> lines) {
    emit(kOpDialogCenter, 0u, 0u, 0u);
    for (std::string_view line : lines) {
      emit_text(line);
    }
    emit(kOpClearDialog, 0u, 0u, 0u);
  }

  void emit_transition_to_scene(std::uint16_t scene_id,
                                std::string_view on_enter_label) {
    emit(kOpFadeOut, 2u, 0u, 0u);
    emit(kOpSetPalette, 0u, 0u, 0u);
    emit_set_scene_script_label(scene_id, on_enter_label);
    emit(kOpChangeScene, scene_id, 0u, 0u);
    emit(kOpEnd, 0u, 0u, 0u);
  }

  void emit_yueru_awakening_gear() {
    // Restore Lin Yueru's overworld walk sprite (7) and equip her authentic
    // endgame Phoenix/Jade Maiden loadout onto role index 2 (0-based).
    emit(kOpSetRoleSprite, 2u, 7u, 0xFFFFu);
    for (std::uint16_t equip_script : kYueruEquipScripts) {
      emit(kOpCallSub, equip_script, 2u, 0u);
    }
  }

  bool resolve_fixups() {
    if (!ok_) {
      return false;
    }
    for (const Fixup& fx : fixups_) {
      const auto it = labels_.find(fx.label);
      if (it == labels_.end()) {
        fail("Unresolved endings script label: " + fx.label);
        return false;
      }
      ScriptInst& inst = scripts_[fx.inst_idx];
      if (fx.operand_slot == 0u) {
        inst.a = it->second;
      } else if (fx.operand_slot == 1u) {
        inst.b = it->second;
      } else {
        inst.c = it->second;
      }
    }
    return true;
  }

 private:
  struct Fixup {
    std::size_t inst_idx = 0u;
    std::uint8_t operand_slot = 0u;
    std::string label;
  };

  void fail(std::string msg) {
    if (ok_) {
      ok_ = false;
      error_ = std::move(msg);
    }
  }

  std::vector<ScriptInst>& scripts_;
  std::vector<std::uint32_t>& msg_offsets_;
  std::vector<std::uint8_t>& m_msg_;
  const std::unordered_set<std::uint16_t>* wor16_set_ = nullptr;
  std::unordered_map<std::string, std::uint16_t> msg_cache_;
  std::unordered_map<std::string, std::uint16_t> labels_;
  std::vector<Fixup> fixups_;
  bool ok_ = true;
  std::string error_;
};

void emit_route_phase2_boss(EndingsPatchBuilder& b, std::string_view entry_lbl,
                            std::string_view retry_lbl,
                            std::string_view defeat_lbl,
                            std::string_view victory_lbl, bool with_yueru,
                            bool pearl_empowered) {
  b.bind(entry_lbl);
  if (with_yueru) {
    b.emit_speech(true, kFaceYueruProud, "林月如：",
                  {"呆瓜小賊，這種時候怎麼能", "少了我林月如呢！"});
    b.emit_speech(false, kFaceXiaoyaoCheerful, "李逍遙：",
                  {"月如？！妳真的醒過來了！"});
    b.emit_speech(true, kFaceLingerWarm, "趙靈兒：",
                  {"林姐姐！太好了．．！"});
    b.emit_speech(false, kFaceYueruFeisty, "林月如：",
                  {"聖姑施法加上五靈珠引魂，", "我總算趕上了！快收拾這怪物"});
    b.emit_yueru_awakening_gear();
    b.emit(kOpSetParty, 1u, 2u, 3u);
    b.emit_full_party_recovery();
    b.emit_narration({"五靈珠神光籠罩，眾人體力", "真氣全復，月如神裝附體！"});
  } else {
    b.emit(kOpSetParty, 1u, 2u, 5u);
    b.emit_full_party_recovery();
    if (pearl_empowered) {
      b.emit_narration({"五靈珠神光護體，眾人體力", "與真氣全數恢復！"});
    } else {
      b.emit_narration({"女媧靈力護體，眾人體力", "與真氣全數恢復！"});
    }
    b.emit_speech(false, kFaceXiaoyaoDetermined, "李逍遙：",
                  {"合體水魔獸休想逞兇！大家", "齊心協力，一口氣擊敗牠！"});
  }

  b.bind(retry_lbl);
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  b.emit(kOpSetBattleMusic, kMusicBossFinal, 0u, 0u);
  b.emit(kOpSetBattleField, kBattleFieldAbyss, 0u, 0u);
  b.emit_start_battle_label(kTeamWaterBeast, defeat_lbl);
  b.emit_jump_label(victory_lbl);

  b.bind(defeat_lbl);
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  if (pearl_empowered) {
    b.emit_narration({"五靈珠發出柔和金光，護住", "眾人心脈免受重創！"});
  } else {
    b.emit_narration({"女媧靈力化作柔和金光，護住", "眾人心脈免受重創！"});
  }
  b.emit(kOpDialogCenter, 0u, 0u, 0u);
  b.emit_text("要恢復靈力再戰合體水魔獸嗎？");
  b.emit_jump_if_no("canonical_fallback");
  b.emit(kOpClearDialog, 0u, 0u, 0u);
  b.emit_full_party_recovery();
  b.emit_jump_label(retry_lbl);
}

void emit_golden_route(EndingsPatchBuilder& b) {
  emit_route_phase2_boss(b, "route_golden", "golden_boss_fight",
                         "golden_boss_defeat", "golden_victory", true, true);

  b.bind("golden_victory");
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  b.emit(kOpFadeOutMusic, 1u, 0u, 0u);
  b.emit_narration({"合體水魔獸化作靈光消散，", "肆虐南邵的大洪水漸漸退去！"});
  b.emit_transition_to_scene(kSceneSaintAuntHouse, "golden_act1_aunt");

  // Act I: Saint Aunt's Cottage (Scene 173) — ALL 4 heroes + baby Yiru + Aunt!
  b.bind("golden_act1_aunt");
  b.emit(kOpSetSceneScript, kSceneSaintAuntHouse, 0u, 0u);
  // Hide stale bedridden Ling'er (3014) / Yueru (3021) & transient clones.
  for (std::uint16_t ev :
       {3012u, 3013u, 3014u, 3015u, 3016u, 3018u, 3021u}) {
    b.emit(kOpSetEventState, ev, 0u, 0u);
  }
  // Show Anu (3017), Saint Aunt (3019), and baby Yiru on the bed (3022)
  // alongside the 3 active party members (Xiaoyao, Ling'er, Yueru).
  b.emit(kOpSetEventState, 3017u, 1u, 0u);
  b.emit(kOpSetEventState, 3019u, 2u, 0u);
  b.emit(kOpSetEventState, 3022u, 1u, 0u);
  b.emit(kOpSetRoleSprite, 2u, 7u, 0xFFFFu);
  b.emit(kOpSetParty, 1u, 2u, 3u);
  b.emit(kOpSetPartyPos, 17u, 32u, 0u);
  b.emit(kOpSetPartyDir, 2u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicSaintAunt, 0u, 0u);
  b.emit(kOpClearDialog, 0u, 2u, 0u);
  b.emit(kOpDelay, 6u, 0u, 0u);

  b.emit_narration({"數月之後，南邵大理恢復和平", "眾人齊聚聖姑家共慶團圓。"});
  b.emit_speech(true, kFaceSaintAunt, "老婆婆：",
                {"呵呵．．老身活了這把年紀，", "頭一回見人真能逆天改命！"});
  b.emit_speech(false, kFaceAnuGiggle, "阿奴：",
                {"嘻嘻！憶如妳看，爹爹、靈兒", "姐姐和月如姐姐都在這兒呢！"});
  b.emit_speech(true, kFaceLingerWarm, "趙靈兒：",
                {"多虧婆婆妙手回春，還有阿奴", "細心照顧憶如，真的謝謝妳們"});
  b.emit_speech(false, kFaceYueruProud, "林月如：",
                {"哼∼呆瓜，先前說好要一起", "吃到老、玩到老，不許反悔！"});
  b.emit_speech(true, kFaceXiaoyaoCheerful, "李逍遙：",
                {"那是自然！靈兒、月如、阿奴", "還有小憶如，咱們永不分離！"});
  b.emit_transition_to_scene(kSceneFairyIsland, "golden_act2_island");

  // Act II: Pristine Outdoor Fairy Island Lotus Pond (Scene 16, map=7).
  b.bind("golden_act2_island");
  b.emit(kOpSetSceneScript, kSceneFairyIsland, 0u, 0u);
  b.emit(kOpSetParty, 1u, 2u, 3u);
  b.emit(kOpSetPartyPos, 56u, 60u, 0u);
  b.emit(kOpSetPartyDir, 0u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicFairyIsland, 0u, 0u);
  b.emit(kOpClearDialog, 0u, 2u, 0u);
  b.emit(kOpDelay, 6u, 0u, 0u);

  b.emit_narration({"春風送暖，仙靈島水月宮前", "蓮花再度盛開，宛如仙境。"});
  b.emit_speech(true, kFaceLingerRadiant, "趙靈兒：",
                {"逍遙哥哥、林姐姐，這裡就是", "咱們一家人永遠的歸宿了。"});
  b.emit_speech(false, kFaceXiaoyaoSmile, "李逍遙：",
                {"哈哈，阿奴還說每逢花開時節", "便吹著笛子飛來島上找我們！"});
  b.emit_speech(true, kFaceYueruWarm, "林月如：",
                {"真好∼既得仙靈清靜，又能與", "知己相伴，此生再無遺憾了！"});
  b.emit_narration({"「天上人間　大團圓結局」", "願有情人終成伴侶，歲月長安"});
  b.emit(kOpFadeOut, 3u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicEndingSad, 0u, 0u);
  b.emit(kOpJump, kCanonicalGalleryResume, 0u, 0u);
}

void emit_linger_route(EndingsPatchBuilder& b) {
  emit_route_phase2_boss(b, "route_linger", "linger_boss_fight",
                         "linger_boss_defeat", "linger_victory", false, true);

  b.bind("linger_victory");
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  b.emit(kOpFadeOutMusic, 1u, 0u, 0u);
  b.emit_narration({"合體水魔獸化作靈光消散，", "肆虐南邵的大洪水漸漸退去！"});
  b.emit_narration({"五靈珠淨化了水魔獸的魔氣，", "靈兒平安落回逍遙懷中！"});
  b.emit_speech(false, kFaceXiaoyaoSmile, "李逍遙：",
                {"太好了．．靈兒，妳沒事！"});
  b.emit_transition_to_scene(kSceneFairyIsland, "linger_epilogue_island");

  b.bind("linger_epilogue_island");
  b.emit(kOpSetSceneScript, kSceneFairyIsland, 0u, 0u);
  b.emit(kOpSetParty, 1u, 2u, 0u);
  b.emit(kOpSetPartyPos, 56u, 60u, 0u);
  b.emit(kOpSetPartyDir, 0u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicFairyIsland, 0u, 0u);
  b.emit(kOpClearDialog, 0u, 2u, 0u);
  b.emit(kOpDelay, 6u, 0u, 0u);

  b.emit_narration({"安頓好大理百廢待興的國事，", "兩人帶著小憶如重返仙靈島。"});
  b.emit_speech(true, kFaceLingerRadiant, "趙靈兒：",
                {"逍遙哥哥，水月宮的荷花開得", "比從前更美，就像咱們初見時"});
  b.emit_speech(false, kFaceXiaoyaoSmile, "李逍遙：",
                {"從今以後，我再也不鬆開妳的", "手，陪妳看遍島上日出日落。"});
  b.emit_speech(true, kFaceLingerWarm, "趙靈兒：",
                {"嗯∼只要一家三口平平安安，", "便是靈兒此生最大的幸福。"});
  b.emit_narration({"「仙靈島歸隱　靈兒結局」", "碧水蓮舟伴相思，一生一雙人"});
  // Jump directly to vanilla `0x1144` staff credits (palette 5), skipping the
  // canonical sad gallery where Yueru waits alone in the snow.
  b.emit(kOpFadeOut, 3u, 0u, 0u);
  b.emit(kOpSetPalette, 5u, 0u, 0u);
  b.emit(kOpJump, kCanonicalCreditsResume, 0u, 0u);
}

void emit_yueru_route(EndingsPatchBuilder& b) {
  emit_route_phase2_boss(b, "route_yueru", "yueru_boss_fight",
                         "yueru_boss_defeat", "yueru_victory", true, true);

  b.bind("yueru_victory");
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  b.emit(kOpFadeOutMusic, 1u, 0u, 0u);
  b.emit_narration({"合體水魔獸化作靈光消散，", "肆虐南邵的大洪水漸漸退去！"});
  b.emit_narration({"水魔獸雖已伏誅，但大地元氣", "重創。靈兒決意入神殿靜修，",
                    "以靈力慢慢撫平南邵山河傷痕"});
  b.emit_speech(true, kFaceLingerPrincess, "趙靈兒：",
                {"林姐姐，逍遙哥哥和憶如就先", "託付給妳照顧，定要等我歸來"});
  b.emit_speech(false, kFaceYueruWarm, "林月如：",
                {"放心吧靈兒，呆瓜和憶如就", "交給我，誰敢欺負我絕不輕饒"});
  b.emit_transition_to_scene(kSceneLinManor, "yueru_epilogue_manor");

  b.bind("yueru_epilogue_manor");
  b.emit(kOpSetSceneScript, kSceneLinManor, 0u, 0u);
  b.emit(kOpSetRoleSprite, 2u, 7u, 0xFFFFu);
  b.emit(kOpSetParty, 1u, 3u, 0u);
  b.emit(kOpSetPartyPos, 34u, 78u, 0u);
  b.emit(kOpSetPartyDir, 0u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicSuzhou, 0u, 0u);
  b.emit(kOpClearDialog, 0u, 2u, 0u);
  b.emit(kOpDelay, 6u, 0u, 0u);

  b.emit_narration({"回到蘇州林家堡，燈火溫暖，", "久違的歡笑再度充滿林府上下"});
  b.emit_speech(true, kFaceYueruProud, "林月如：",
                {"呆瓜小賊，收拾好行囊了嗎？", "帶著憶如，該出發遊歷江湖了"});
  b.emit_speech(false, kFaceXiaoyaoCheerful, "李逍遙：",
                {"遵命林大小姐！說好要陪妳", "吃到老、玩到老，天涯我都跟"});
  b.emit_narration({"「紅顏如月　江湖相伴結局」", "仗劍紅塵並肩行，吃到老玩到老"});
  // Seamlessly enter vanilla `0x1137` golden sunset gallery & staff credits.
  b.emit(kOpFadeOut, 3u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicEndingSad, 0u, 0u);
  b.emit(kOpJump, kCanonicalGalleryResume, 0u, 0u);
}

void emit_anu_route(EndingsPatchBuilder& b) {
  emit_route_phase2_boss(b, "route_anu", "anu_boss_fight", "anu_boss_defeat",
                         "anu_victory", false, false);

  b.bind("anu_victory");
  b.emit(kOpSetPalette, 0u, 0u, 0u);
  b.emit(kOpFadeOutMusic, 1u, 0u, 0u);
  b.emit_narration({"合體水魔獸化作靈光消散，", "肆虐南邵的大洪水漸漸退去！"});
  b.emit_narration({"逍遙與阿奴合力斬滅水魔獸，", "白苗黑苗重歸於好，萬民歡騰"});
  b.emit_narration({"靈兒留在神殿安頓大理國事，", "並細心照顧小憶如與南邵子民"});
  b.emit_transition_to_scene(kSceneDaliShrine, "anu_epilogue_shrine");

  b.bind("anu_epilogue_shrine");
  b.emit(kOpSetSceneScript, kSceneDaliShrine, 0u, 0u);
  b.emit(kOpSetParty, 1u, 5u, 0u);
  b.emit(kOpSetPartyPos, 16u, 91u, 0u);
  b.emit(kOpSetPartyDir, 2u, 0u, 0u);
  b.emit(kOpPlayMusic, kMusicDali, 0u, 0u);
  b.emit(kOpClearDialog, 0u, 2u, 0u);
  b.emit(kOpDelay, 6u, 0u, 0u);

  b.emit_narration({"大理女媧祭壇微風輕吹，遠方", "雲海翻湧，戰火終於化作平靜"});
  b.emit_speech(true, kFaceAnuGentle, "阿奴：",
                {"逍遙哥哥，事情都結束了．．", "你是不是馬上要回中原去了？"});
  b.emit_speech(false, kFaceXiaoyaoSmile, "李逍遙：",
                {"傻丫頭，這次我不走了。我想", "留在苗疆陪妳，御劍同遊天下"});
  b.emit_speech(true, kFaceAnuJoy, "阿奴：",
                {"真的嗎？！太好了！那以後", "每天吹笛給你聽，不許偷溜喔"});
  b.emit_speech(false, kFaceXiaoyaoCheerful, "李逍遙：",
                {"一言為定！走吧，咱們乘劍上", "雲端，看看這片太平山河！"});
  b.emit_narration({"「苗疆情緣　劍仙伴侶結局」", "笛聲悠揚伴劍影，雲海共逍遙"});
  // Jump directly to vanilla `0x1144` staff credits (palette 5), skipping the
  // canonical sad cliff-farewell gallery (`0x1137..0x1143`).
  b.emit(kOpFadeOut, 3u, 0u, 0u);
  b.emit(kOpSetPalette, 5u, 0u, 0u);
  b.emit(kOpJump, kCanonicalCreditsResume, 0u, 0u);
}

void emit_branching_dispatcher(EndingsPatchBuilder& b, EndingsMode mode) {
  // Entry point jumped to from patched `0x1123` (immediately after 0x1122).
  b.bind("branch_entry");
  // Hide transient bridge climax NPC clones (`5054..5059`) before redrawing
  // Scene 281 so Bayi / duplicate party sprites do not linger behind the party.
  for (std::uint16_t ev : {5054u, 5055u, 5056u, 5057u, 5058u, 5059u}) {
    b.emit(kOpSetEventState, ev, 0u, 0u);
  }
  b.emit(kOpClearDialog, 0u, 0u, 0u);
  b.emit(kOpSetPalette, 0u, 0u, 0u);

  if (mode == EndingsMode::Golden) {
    b.emit_jump_label("route_golden");
  } else if (mode == EndingsMode::Linger) {
    b.emit_jump_label("route_linger");
  } else if (mode == EndingsMode::Yueru) {
    b.emit_jump_label("route_yueru");
  } else if (mode == EndingsMode::Anu) {
    b.emit_jump_label("route_anu");
  } else {
    // Organic `--endings branching`: dramatic climax dialogue + fate prompt.
    b.emit_speech(true, kFaceLingerPrincess, "趙靈兒：",
                  {"不好！拜月與水魔獸合體了！", "逍遙哥哥，快帶阿奴離開這裡",
                   "我以女媧血脈與牠同歸於盡！"});
    b.emit_speech(false, kFaceXiaoyaoDetermined, "李逍遙：",
                  {"不行！我絕不讓妳獨自犧牲！", "五靈珠正在共鳴．．大家一起",
                   "上，定能斬斷這場宿命！"});

    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("是否逆天改命，迎戰水魔獸？");
    b.emit_jump_if_no("canonical_fallback");
    b.emit(kOpClearDialog, 0u, 0u, 0u);

    // Check Six Spirit Pearls (聖靈珠 + 風/雷/水/火/土靈珠), accepting either
    // unequipped inventory (`0x0058`) OR equipped on an active party member
    // (`0x0086`) so players wearing pearls for Bayi are never locked out.
    b.emit_check_item_or_equipped(kItemHolyPearl, "holy", "tier_anu_only");
    b.emit_check_item_or_equipped(kItemWindPearl, "wind", "tier_anu_only");
    b.emit_check_item_or_equipped(kItemThunderPearl, "thunder", "tier_anu_only");
    b.emit_check_item_or_equipped(kItemWaterPearl, "water", "tier_anu_only");
    b.emit_check_item_or_equipped(kItemFirePearl, "fire", "tier_anu_only");
    b.emit_check_item_or_equipped(kItemEarthPearl, "earth", "tier_anu_only");
    // Check 36 extra Puppet Worms (傀儡蟲 >= 36) for Yueru's full revival.
    b.emit_check_item(kItemPuppetWorm, kRequiredPuppetWorms, "tier_pearls_only");

    // Tier 1: All 6 Spirit Pearls + >= 36 Puppet Worms (Full 5-route menu).
    b.emit_narration({"聖靈珠與五靈珠靈光大盛！", "囊中三十六隻傀儡蟲化作金光",
                      "破空飛往聖姑家，喚回一縷魂"});
    b.bind("menu_full_loop");
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("五靈齊聚，月如亦將醒來！");
    b.emit_text("開啟「天上人間大團圓結局」？");
    b.emit_jump_if_no("menu_full_ask_linger");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_golden");

    b.bind("menu_full_ask_linger");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「仙靈島歸隱靈兒結局」？");
    b.emit_jump_if_no("menu_full_ask_yueru");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_linger");

    b.bind("menu_full_ask_yueru");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「紅顏如月相伴結局」？");
    b.emit_jump_if_no("menu_full_ask_anu");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_yueru");

    b.bind("menu_full_ask_anu");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「苗疆情緣劍仙結局」？");
    b.emit_jump_if_no("menu_full_ask_retry");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_anu");

    b.bind("menu_full_ask_retry");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("尚未選定歸宿，要重新選擇嗎？");
    b.emit_jump_if_no("canonical_confirm");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("menu_full_loop");

    // Tier 2: All 6 Spirit Pearls, but < 36 Puppet Worms (Ling'er / Anu / Canon).
    b.bind("tier_pearls_only");
    b.emit_narration({"五靈珠與聖靈珠齊鳴護主，", "足以護住靈兒並鎮壓水魔獸！"});
    b.emit_narration({"可惜尚缺三十六隻傀儡蟲，", "月如仍須留在聖姑家靜養．．"});
    b.bind("menu_pearl_loop");
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「仙靈島歸隱靈兒結局」？");
    b.emit_jump_if_no("menu_pearl_ask_anu");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_linger");

    b.bind("menu_pearl_ask_anu");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「苗疆情緣劍仙結局」？");
    b.emit_jump_if_no("menu_pearl_ask_retry");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_anu");

    b.bind("menu_pearl_ask_retry");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("尚未選定歸宿，要重新選擇嗎？");
    b.emit_jump_if_no("canonical_confirm");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("menu_pearl_loop");

    // Tier 3: Missing Spirit Pearls (Anu Miaojiang / Canonical).
    b.bind("tier_anu_only");
    b.emit_speech(false, kFaceXiaoyaoDetermined, "李逍遙：",
                  {"雖未集齊五靈珠，阿奴與我", "並肩施法，也能擋住這妖獸！"});
    b.emit(kOpDialogCenter, 0u, 0u, 0u);
    b.emit_text("開啟「苗疆情緣劍仙結局」？");
    b.emit_jump_if_no("canonical_confirm");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_jump_label("route_anu");

    b.bind("canonical_confirm");
    b.emit(kOpClearDialog, 0u, 0u, 0u);
    b.emit_narration({"既然如此，便依原本宿命吧．．"});
    b.emit_jump_label("canonical_fallback");
  }

  // Canonical 1995 fallback: cleanly resume untouched `0x1124..0x1152`.
  b.bind("canonical_fallback");
  b.emit(kOpClearDialog, 0u, 0u, 0u);
  b.emit(kOpJump, kCanonicalFloodResume, 0u, 0u);
}

void emit_saint_aunt_hint(EndingsPatchBuilder& b) {
  // Replaces vanilla `0x8039..0x803B` via an unconditional jump from `0x8039`
  // and jumps back cleanly to `0x803C` (`RemoveItem 36 傀儡蟲`), avoiding any
  // mid-dialog `CallSub` (`0x0004`) transition.
  b.bind("saint_aunt_hint");
  b.emit(kOpDialogLower, kFaceSaintAunt, 0u, 0u);
  b.emit(kOpShowText, kAnchorAuntSpeakerMsgId, 0u, 0u);
  b.emit(kOpShowText, kAnchorAuntMsgId, 0u, 0u);
  b.emit(kOpWaitKeyClear, 0u, 0u, 0u);
  b.emit_text("只是這三十六隻傀儡蟲，僅能");
  b.emit_text("暫保林姑娘肉身不壞。");
  b.emit(kOpWaitKeyClear, 0u, 0u, 0u);
  b.emit_text("若想真正替她逆天還魂，日後");
  b.emit_text("須再集齊三十六隻傀儡蟲，並");
  b.emit_text("合聖靈珠與五靈珠之力引魂！");
  b.emit(kOpClearDialog, 0u, 0u, 0u);
  b.emit(kOpJump, kAnchorAuntResume, 0u, 0u);
}

}  // namespace

bool parse_endings_mode(std::string_view text, EndingsMode& out) noexcept {
  char buf[16];
  const std::string_view up = util::ascii_upper_stack(text, buf);
  if (up == "CANONICAL" || up == "ORIGINAL" || up == "1995" ||
      up == "DEFAULT") {
    out = EndingsMode::Canonical;
    return true;
  }
  if (up == "BRANCHING" || up == "BRANCH" || up == "ALL") {
    out = EndingsMode::Branching;
    return true;
  }
  if (up == "GOLDEN" || up == "REUNION" || up == "TRUE") {
    out = EndingsMode::Golden;
    return true;
  }
  if (up == "LINGER" || up == "LING") {
    out = EndingsMode::Linger;
    return true;
  }
  if (up == "YUERU") {
    out = EndingsMode::Yueru;
    return true;
  }
  if (up == "ANU") {
    out = EndingsMode::Anu;
    return true;
  }
  return false;
}

const char* endings_mode_name(EndingsMode mode) noexcept {
  switch (mode) {
    case EndingsMode::Canonical:
      return "canonical";
    case EndingsMode::Branching:
      return "branching";
    case EndingsMode::Golden:
      return "golden";
    case EndingsMode::Linger:
      return "linger";
    case EndingsMode::Yueru:
      return "yueru";
    case EndingsMode::Anu:
      return "anu";
  }
  return "canonical";
}

bool encode_endings_big5(std::string_view utf8,
                         std::span<const std::uint8_t> wor16_asc,
                         std::vector<std::uint8_t>& out_big5,
                         std::string* out_error) {
  if (!validate_wor16_asc(wor16_asc, out_error)) {
    out_big5.clear();
    return false;
  }
  if (wor16_asc.empty()) {
    return encode_utf8_with_set(utf8, nullptr, out_big5, out_error);
  }
  const auto wor16_set = build_wor16_set(wor16_asc);
  return encode_utf8_with_set(utf8, &wor16_set, out_big5, out_error);
}

bool build_endings_archive_overrides(
    EndingsMode mode, std::span<const std::uint8_t> base_sss_mkf,
    std::span<const std::uint8_t> base_m_msg,
    std::span<const std::uint8_t> wor16_asc, PatchedEndingsArchives& out,
    std::string* out_error) {
  out = PatchedEndingsArchives{};
  if (mode == EndingsMode::Canonical) {
    if (out_error != nullptr) {
      *out_error = "Canonical endings mode requires no archive overrides.";
    }
    return false;
  }
  if (!validate_wor16_asc(wor16_asc, out_error)) {
    return false;
  }
  if (base_sss_mkf.size() < kSssHeaderBytes) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF is truncated (smaller than 24-byte MKF header).";
    }
    return false;
  }

  std::array<std::uint32_t, kSssChunkCount + 1u> offs{};
  for (std::size_t i = 0u; i <= kSssChunkCount; ++i) {
    offs[i] = util::read_le32(base_sss_mkf.data() + i * 4u);
  }
  if (offs[0] != kSssHeaderBytes || offs[kSssChunkCount] != base_sss_mkf.size()) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF MKF header offsets do not match archive layout.";
    }
    return false;
  }
  for (std::size_t i = 0u; i < kSssChunkCount; ++i) {
    if (offs[i] > offs[i + 1u]) {
      if (out_error != nullptr) {
        *out_error = "SSS.MKF MKF header offsets are not monotonic.";
      }
      return false;
    }
  }

  const std::size_t msg_offs_bytes = offs[4] - offs[3];
  const std::size_t scripts_bytes = offs[5] - offs[4];
  if (msg_offs_bytes < 8u || (msg_offs_bytes % 4u) != 0u) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF Chunk 3 (message offsets) has invalid size.";
    }
    return false;
  }
  if (scripts_bytes < (static_cast<std::size_t>(kAnchorAuntResume) + 1u) * 8u ||
      (scripts_bytes % 8u) != 0u) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF Chunk 4 (script entries) has invalid size.";
    }
    return false;
  }

  const std::size_t base_msg_off_count = msg_offs_bytes / 4u;
  std::vector<std::uint32_t> msg_offsets(base_msg_off_count);
  for (std::size_t i = 0u; i < base_msg_off_count; ++i) {
    msg_offsets[i] = util::read_le32(base_sss_mkf.data() + offs[3] + i * 4u);
    if (i > 0u && msg_offsets[i] < msg_offsets[i - 1u]) {
      if (out_error != nullptr) {
        *out_error = "SSS.MKF Chunk 3 message offsets are not monotonic.";
      }
      return false;
    }
  }
  if (msg_offsets.back() > base_m_msg.size()) {
    if (out_error != nullptr) {
      *out_error = "M.MSG is shorter than SSS.MKF message offset sentinel.";
    }
    return false;
  }
  if (msg_offsets.size() <= static_cast<std::size_t>(kAnchorAuntMsgId) + 1u) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF Chunk 3 lacks expected 1995 DOS PAL message table.";
    }
    return false;
  }

  const std::size_t base_script_count = scripts_bytes / 8u;
  if (base_script_count >= 0xF000u) {
    if (out_error != nullptr) {
      *out_error = "SSS.MKF ScriptEntry table lacks free headroom.";
    }
    return false;
  }
  std::vector<ScriptInst> scripts(base_script_count);
  for (std::size_t i = 0u; i < base_script_count; ++i) {
    const std::uint8_t* p = base_sss_mkf.data() + offs[4] + i * 8u;
    scripts[i] = ScriptInst{
        util::read_le16(p + 0u),
        util::read_le16(p + 2u),
        util::read_le16(p + 4u),
        util::read_le16(p + 6u),
    };
  }

  // Verify vanilla anchor instructions before patching so incompatible or
  // third-party modified archives never suffer blind bytecode corruption.
  if (scripts[kAnchorAbyssHook].op != kOpClearDialog ||
      scripts[kCanonicalFloodResume].op != kOpPlayMusic ||
      scripts[kCanonicalGalleryResume].op != kOpSetPalette ||
      scripts[kCanonicalGalleryResume].a != 8u ||
      scripts[kCanonicalCreditsResume].op != kOpFadeOutMusic ||
      scripts[kCanonicalCreditsResume].a != 1u ||
      scripts[kAnchorAuntDialogStart].op != kOpDialogLower ||
      scripts[kAnchorAuntDialogStart].a != kFaceSaintAunt ||
      scripts[kAnchorAuntSpeaker].op != kOpShowText ||
      scripts[kAnchorAuntSpeaker].a != kAnchorAuntSpeakerMsgId ||
      scripts[kAnchorAuntTurnIn].op != kOpShowText ||
      scripts[kAnchorAuntTurnIn].a != kAnchorAuntMsgId ||
      scripts[kAnchorAuntResume].op != kOpRemoveItem ||
      scripts[kAnchorAuntResume].a != kItemPuppetWorm ||
      scripts[kAnchorAuntResume].b != kRequiredPuppetWorms) {
    if (out_error != nullptr) {
      *out_error =
          "SSS.MKF script anchors do not match expected 1995 DOS PAL layout.";
    }
    return false;
  }

  std::vector<std::uint8_t> m_msg(base_m_msg.begin(),
                                  base_m_msg.begin() + msg_offsets.back());
  std::unordered_set<std::uint16_t> wor16_set;
  if (!wor16_asc.empty()) {
    wor16_set = build_wor16_set(wor16_asc);
  }

  EndingsPatchBuilder builder(
      scripts, msg_offsets, m_msg,
      wor16_asc.empty() ? nullptr : &wor16_set);

  const std::uint16_t branch_entry_addr = builder.here();
  emit_branching_dispatcher(builder, mode);
  if (mode == EndingsMode::Branching || mode == EndingsMode::Golden) {
    emit_golden_route(builder);
  }
  if (mode == EndingsMode::Branching || mode == EndingsMode::Linger) {
    emit_linger_route(builder);
  }
  if (mode == EndingsMode::Branching || mode == EndingsMode::Yueru) {
    emit_yueru_route(builder);
  }
  if (mode == EndingsMode::Branching || mode == EndingsMode::Anu) {
    emit_anu_route(builder);
  }

  if (mode == EndingsMode::Branching) {
    const std::uint16_t aunt_hint_addr = builder.here();
    emit_saint_aunt_hint(builder);
    scripts[kAnchorAuntDialogStart] =
        ScriptInst{kOpJump, aunt_hint_addr, 0u, 0u};
  }

  if (!builder.resolve_fixups()) {
    if (out_error != nullptr) {
      *out_error = builder.error();
    }
    return false;
  }

  // Patch the endgame abyss climax (`0x1123`) to enter our dispatcher.
  scripts[kAnchorAbyssHook] = ScriptInst{kOpJump, branch_entry_addr, 0u, 0u};

  // Pad virtual `M.MSG` to even byte alignment for clean DOS/XMS handling.
  if ((m_msg.size() & 1u) != 0u) {
    m_msg.push_back(0u);
  }

  const std::uint64_t new_chunk3_bytes =
      static_cast<std::uint64_t>(msg_offsets.size()) * 4u;
  const std::uint64_t new_chunk4_bytes =
      static_cast<std::uint64_t>(scripts.size()) * 8u;
  const std::uint64_t new_off4 =
      static_cast<std::uint64_t>(offs[3]) + new_chunk3_bytes;
  const std::uint64_t new_off5 = new_off4 + new_chunk4_bytes;
  if (new_off5 > std::numeric_limits<std::uint32_t>::max()) {
    if (out_error != nullptr) {
      *out_error = "Patched SSS.MKF exceeds 32-bit MKF offset range.";
    }
    return false;
  }

  std::vector<std::uint8_t> new_sss(static_cast<std::size_t>(new_off5), 0u);
  // Copy unchanged Chunk 0..2 payloads (`offs[0]..offs[3]`).
  std::copy(base_sss_mkf.begin() + offs[0], base_sss_mkf.begin() + offs[3],
            new_sss.begin() + offs[0]);

  std::array<std::uint32_t, kSssChunkCount + 1u> new_offs = offs;
  new_offs[4] = static_cast<std::uint32_t>(new_off4);
  new_offs[5] = static_cast<std::uint32_t>(new_off5);
  for (std::size_t i = 0u; i <= kSssChunkCount; ++i) {
    util::write_le32(new_sss.data() + i * 4u, new_offs[i]);
  }
  for (std::size_t i = 0u; i < msg_offsets.size(); ++i) {
    util::write_le32(new_sss.data() + new_offs[3] + i * 4u, msg_offsets[i]);
  }
  for (std::size_t i = 0u; i < scripts.size(); ++i) {
    std::uint8_t* p = new_sss.data() + new_offs[4] + i * 8u;
    util::write_le16(p + 0u, scripts[i].op);
    util::write_le16(p + 2u, scripts[i].a);
    util::write_le16(p + 4u, scripts[i].b);
    util::write_le16(p + 6u, scripts[i].c);
  }

  out.sss_mkf = std::move(new_sss);
  out.m_msg = std::move(m_msg);
  out.added_messages =
      static_cast<std::uint32_t>(msg_offsets.size() - base_msg_off_count);
  out.added_scripts =
      static_cast<std::uint32_t>(scripts.size() - base_script_count);
  out.chunk3_bytes = static_cast<std::uint32_t>(new_chunk3_bytes);
  out.chunk4_bytes = static_cast<std::uint32_t>(new_chunk4_bytes);
  return true;
}

bool install_endings_vfs_overrides(CaseInsensitiveVfs& vfs, EndingsMode mode,
                                   std::string* out_error, XmsManager* xms) {
  // PAL!.EXE hardcodes XMS AH=09h requests of 52 KB for SSS.MKF Chunk 3
  // (`msg_offsets`) and 332 KB for Chunk 4 (`ScriptEntry`). Manage only those
  // two overrides so unrelated floors (e.g. `78 -> 80 KB` `WOR16.FON`) remain
  // intact across mode changes.
  constexpr std::uint32_t kPalChunk3AllocKb = 52u;
  constexpr std::uint32_t kPalChunk4AllocKb = 332u;
  if (xms != nullptr) {
    xms->clear_emb_min_kb_override(kPalChunk3AllocKb);
    xms->clear_emb_min_kb_override(kPalChunk4AllocKb);
  }
  if (mode == EndingsMode::Canonical) {
    vfs.clear_memory_override("SSS.MKF");
    vfs.clear_memory_override("M.MSG");
    return true;
  }

  // Clear any prior overrides before installing new ones, and read immutable
  // base archives directly from `root_dir_` / `embedded_vfs_` so stale files
  // in `save_dir_` can never corrupt or double-patch the ending tables.
  vfs.clear_memory_override("SSS.MKF");
  vfs.clear_memory_override("M.MSG");

  std::vector<std::uint8_t> base_sss;
  std::vector<std::uint8_t> base_msg;
  if (!vfs.read_base_asset_bytes("SSS.MKF", base_sss)) {
    if (out_error != nullptr) {
      *out_error = "Unable to read SSS.MKF for branching endings patch.";
    }
    return false;
  }
  if (!vfs.read_base_asset_bytes("M.MSG", base_msg)) {
    if (out_error != nullptr) {
      *out_error = "Unable to read M.MSG for branching endings patch.";
    }
    return false;
  }
  std::vector<std::uint8_t> wor16_asc;
  (void)vfs.read_base_asset_bytes("WOR16.ASC", wor16_asc);

  PatchedEndingsArchives patched;
  if (!build_endings_archive_overrides(mode, base_sss, base_msg, wor16_asc,
                                       patched, out_error)) {
    return false;
  }
  if (xms != nullptr) {
    const std::uint32_t need_c3_kb = (patched.chunk3_bytes + 1023u) / 1024u + 1u;
    const std::uint32_t need_c4_kb = (patched.chunk4_bytes + 1023u) / 1024u + 1u;
    if (need_c3_kb > kPalChunk3AllocKb) {
      xms->set_emb_min_kb_override(kPalChunk3AllocKb, need_c3_kb);
    }
    if (need_c4_kb > kPalChunk4AllocKb) {
      xms->set_emb_min_kb_override(kPalChunk4AllocKb, need_c4_kb);
    }
  }
  vfs.set_memory_override("SSS.MKF", std::move(patched.sss_mkf),
                          /*read_only=*/true);
  vfs.set_memory_override("M.MSG", std::move(patched.m_msg),
                          /*read_only=*/true);
  return true;
}

}  // namespace pal
