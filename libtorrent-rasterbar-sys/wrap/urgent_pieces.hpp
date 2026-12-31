#ifndef LIBTORRENT_WRAPPER_URGENT_PIECES_HPP_
#define LIBTORRENT_WRAPPER_URGENT_PIECES_HPP_

#include "libtorrent/extensions.hpp"
#include "libtorrent/peer_connection_handle.hpp"
#include "libtorrent/piece_block.hpp"
#include "libtorrent/socket.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/torrent_handle.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace libtorrent_wrapper {

// Gets pieces that somebody waits for right now, like a video player.
//
// A piece with a deadline can still take very long: libtorrent requests each of
// its blocks from one peer, and when that peer is slow or silent, it only asks
// another one under conditions that are often not met, above all right after the
// download has started. So a single block can be missing until nearly the whole
// torrent is downloaded. This requests such blocks from other peers as well.
class UrgentPieces : public lt::torrent_plugin {
public:
  explicit UrgentPieces(lt::torrent_handle torrent);

  // The pieces are urgent for a few seconds, unless this is called again. May be
  // called from any thread.
  void add(std::vector<lt::piece_index_t> const& pieces);

  // called by libtorrent in its network thread
  std::shared_ptr<lt::peer_plugin> new_connection(lt::peer_connection_handle const& peer) override;
  void tick() override;

private:
  // A block that has not arrived yet, and who was asked for it.
  struct Request {
    lt::time_point since;
    std::vector<lt::tcp::endpoint> peers;
  };

  // How long a piece has been urgent, and until when it is.
  struct Urgency {
    lt::time_point since;
    lt::time_point until;
  };

  // The urgent pieces in their order, without the ones that are not any more.
  std::map<lt::piece_index_t, Urgency> get_urgent();

  lt::torrent_handle m_torrent;

  std::mutex m_mutex; // protects m_urgent
  std::map<lt::piece_index_t, Urgency> m_urgent;

  std::vector<lt::peer_connection_handle> m_peers;
  std::map<lt::piece_block, Request> m_requests;
};

} // namespace libtorrent_wrapper

#endif
