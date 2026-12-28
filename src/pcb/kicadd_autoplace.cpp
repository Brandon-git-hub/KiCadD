/*
 * KiCadD M5c: automatic placement. See kicadd_autoplace.h.
 *
 * This file is part of KiCadD and is licensed GPL-3.0-or-later, like KiCad.
 */

#include "pcb/kicadd_autoplace.h"

#include <trigo.h>
#include <geometry/eda_angle.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

namespace kicadd::autoplace
{

namespace
{

VECTOR2I rotated( const VECTOR2I& aOffset, int aRot )
{
    VECTOR2I p = aOffset;
    RotatePoint( p, EDA_ANGLE( 90.0 * ( aRot & 3 ), DEGREES_T ) );
    return p;
}


const VECTOR2I SIDE_DIR[4] = { { -1000, 0 }, { 1000, 0 }, { 0, -1000 }, { 0, 1000 } };   // EDGE_LEFT ..


/// Bounding box of points turned by aRot quarter turns; aFallback when there are none.
BOX2I boxOf( const std::vector<VECTOR2I>& aPoints, int aRot, const BOX2I& aFallback )
{
    BOX2I box;
    bool  first = true;

    for( const VECTOR2I& pt : aPoints )
    {
        VECTOR2I q = rotated( pt, aRot );

        if( first )
            box = BOX2I( q, VECTOR2I( 0, 0 ) );
        else
            box.Merge( q );

        first = false;
    }

    return first ? aFallback : box;
}


/// A straight connection between two pads of a net.
struct EDGE
{
    VECTOR2I a, b;
};

/// ... with its box and net, all of them in one row: what a moved part's are compared with
struct FLAT_EDGE
{
    int  x0, x1, y0, y1;
    int  net;
    EDGE edge;
};

constexpr size_t MAX_TREE = 24;   ///< pads of the biggest net whose connections are looked at


/// Index of a part's shapes on its current side in rotation aRot.
inline int at( const PART& aPart, int aRot )
{
    return ( aPart.back ? 4 : 0 ) + ( aRot & 3 );
}


/// Everything the placer needs per part, precomputed for both sides and the four rotations.
struct WORK
{
    // per side (front 0..3, back 4..7) and rotation: see at()
    BOX2I                 box[8];        ///< courtyard (+ silk) box relative to the anchor
    BOX2I                 cu[8];         ///< pads' box relative to the anchor
    std::vector<VECTOR2I> pad[8];        ///< pad offsets
    std::vector<BOX2I>    padBox[8];     ///< each pad's copper
    std::vector<BOX2I>    holeBox[8];    ///< the copper of the pads with a hole
    bool                  startBack = false;
    bool                  placed = false;
    int                   affPad = -1;   ///< small passive: its pad pulled to ...
    int                   affPart = -1;  ///< ... this part's ...
    int                   affOther = -1; ///< ... pad
    bool                  decap = false; ///< a decoupling cap with its own IC pin (assignDecaps)
};


class PLACER
{
public:
    PLACER( std::vector<PART>& aParts, int aNetCount, const SHAPE_POLY_SET& aOutline, const OPTIONS& aOpt,
            int aVariant = 0 ) :
            m_parts( aParts ),
            m_netCount( aNetCount ),
            m_outline( aOutline ),
            m_opt( aOpt ),
            m_variant( aVariant )
    {
        m_area = m_outline.BBox();
        m_work.resize( m_parts.size() );
        m_newcomer.assign( m_parts.size(), false );
        m_netPads.resize( m_netCount );

        const BOX2I unit( VECTOR2I( -500000, -500000 ), VECTOR2I( 1000000, 1000000 ) );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            PART& p = m_parts[i];

            // its own side from the shape, the other one from the flipped shape (when it has one)
            m_work[i].startBack = p.back;
            const bool flip = p.canFlip && p.flipPadOffset.size() == p.pads.size()
                              && p.flipPadBox.size() == p.pads.size();
            p.canFlip = flip;

            for( int side = 0; side < 2; ++side )
            {
                const bool other = ( side == 1 ) != p.back;
                const bool use = other && flip;

                for( int r = 0; r < 4; ++r )
                {
                    const int k = side * 4 + r;
                    m_work[i].box[k] = boxOf( use ? p.flipOutline : p.outline, r, unit );
                    m_work[i].cu[k] = boxOf( use ? p.flipCopper : p.copper, r, m_work[i].box[k] );

                    for( size_t n = 0; n < p.pads.size(); ++n )
                    {
                        const PAD& pad = p.pads[n];
                        m_work[i].pad[k].push_back( rotated( use ? p.flipPadOffset[n] : pad.offset, r ) );

                        const BOX2I& rel = use ? p.flipPadBox[n] : pad.box;
                        BOX2I        pb( rotated( rel.GetOrigin(), r ), VECTOR2I( 0, 0 ) );
                        pb.Merge( rotated( rel.GetEnd(), r ) );
                        m_work[i].padBox[k].push_back( pb );

                        if( pad.hole )
                            m_work[i].holeBox[k].push_back( pb );
                    }
                }
            }

            for( size_t k = 0; k < p.pads.size(); ++k )
            {
                if( p.pads[k].net >= 0 && p.pads[k].net < m_netCount )
                    m_netPads[p.pads[k].net].push_back( { (int) i, (int) k } );
            }

            m_work[i].placed = !p.movable;
        }

        // Nets that touch a large share of the parts (GND, the main supply on a small board)
        // pull everything to one point: leave them out of the attraction.
        const size_t big = std::max<size_t>( 6, (size_t) std::ceil( 0.3 * m_parts.size() ) );
        m_weight.assign( m_netCount, 0.0 );
        int largest = -1;

        for( int n = 0; n < m_netCount; ++n )
        {
            size_t k = m_netPads[n].size();

            if( largest < 0 || k > m_netPads[largest].size() )
                largest = n;

            if( k >= 2 && k <= big )
                m_weight[n] = 1.0 / ( k - 1 );
        }

        // Small passives: pulled to the nearest pin of the biggest part sharing a net with
        // them, the largest net (ground) aside.
        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const PART& p = m_parts[i];

            if( !p.movable || p.pads.size() > 3 )
                continue;

            int bestPart = -1, bestPad = -1, myPad = -1;

            for( size_t k = 0; k < p.pads.size(); ++k )
            {
                int n = p.pads[k].net;

                if( n < 0 || n == largest )
                    continue;

                for( auto [q, b] : m_netPads[n] )
                {
                    if( q == (int) i || m_parts[q].pads.size() < 4 )
                        continue;

                    if( bestPart < 0 || m_parts[q].pads.size() > m_parts[bestPart].pads.size() )
                    {
                        bestPart = q;
                        bestPad = b;
                        myPad = (int) k;
                    }
                }
            }

            m_work[i].affPart = bestPart;
            m_work[i].affPad = myPad;
            m_work[i].affOther = bestPad;
        }

        pinRules();                 // the agent's pins first: the rest is dealt round them
        assignDecaps( largest );
        m_satellites.resize( m_parts.size() );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_work[i].affPart >= 0 )
                m_satellites[m_work[i].affPart].push_back( (int) i );
        }

        m_nearOf.resize( m_parts.size() );

        for( size_t r = 0; r < m_opt.nearRules.size(); ++r )
        {
            for( int k : m_opt.nearRules[r].parts )
            {
                if( k >= 0 && k < (int) m_parts.size() )
                    m_nearOf[k].push_back( (int) r );
            }
        }

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            PART& p = m_parts[i];

            // a connector over the edge: turned so its opening faces that edge, on its own side
            if( p.overhang && p.mouth >= 0 && p.edgeSide >= 0 && p.edgeSide < EDGE_ANY && p.fixedRot < 0 )
            {
                for( int r = 0; r < 4; ++r )
                {
                    if( MouthAt( p.mouth, r ) == p.edgeSide )
                        p.fixedRot = r;
                }
            }

            if( p.overhang )
                p.canFlip = false;

            if( p.movable && p.fixedRot >= 0 )
                p.rot = p.fixedRot & 3;

            // a decoupling cap: two pads, one on ground (the largest net), tied to an IC pin
            bool decap = m_work[i].decap
                         || ( m_work[i].affPart >= 0 && p.pads.size() == 2
                              && ( p.pads[0].net == largest || p.pads[1].net == largest ) );

            if( p.flipIfSatellite && ( !m_opt.backSatellites || !decap ) )
                p.canFlip = false;

            m_maxHoleGap = std::max( m_maxHoleGap, p.holeGap );
            m_maxEscape = std::max( m_maxEscape, p.escape );
        }

        bucketRebuild();
    }

    /// Each decoupling capacitor gets an IC pin of its own (beta.25). Before, all the caps of a
    /// supply went to one pad: the first of the part with the most pins on it, so four caps for
    /// four VDD pins crowded one pin, and a second IC on the rail got none.
    ///
    ///   caps      C<n> with two pads, one on a ground net, the other on net N
    ///   pins      N's power pins (by their symbol); a board without pin types: N's pads on the
    ///             parts with 4 pads or more. Connectors and an exposed pad (unless it is the
    ///             only one) are left out.
    ///   shares    a cap goes to the IC of its own block when it has one on N, else to the IC
    ///             with the fewest caps per pin; small caps first, so the bulk ones come second
    ///   pin       the least used, then the one farthest from those that have a cap, near the
    ///             outside (a BGA's outer balls before the inner)
    /// Caps that are not to be moved count as having taken the pin they are at.
    void assignDecaps( int aLargest )
    {
        const bool named = std::any_of( m_opt.ground.begin(), m_opt.ground.end(), []( char g ) { return g != 0; } );

        auto ground = [&]( int aNet )
        { return named ? aNet < (int) m_opt.ground.size() && m_opt.ground[aNet] : aNet == aLargest; };

        struct PIN
        {
            int part, pad, used = 0;
        };

        std::map<int, std::vector<std::pair<int, int>>> capsOf;   // net -> (cap, its pad)

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const PART& p = m_parts[i];

            if( !p.cap || p.pads.size() != 2 || p.pads[0].net < 0 || p.pads[1].net < 0 )
                continue;

            for( int k = 0; k < 2; ++k )
            {
                if( ground( p.pads[1 - k].net ) && !ground( p.pads[k].net ) )
                    capsOf[p.pads[k].net].emplace_back( (int) i, k );
            }
        }

        for( auto& [net, caps] : capsOf )
        {
            std::map<int, std::vector<PIN>> ics;   // part -> its pins on the net

            for( const bool typed : { true, false } )
            {
                for( auto [q, b] : m_netPads[net] )
                {
                    const PART& ic = m_parts[q];

                    if( !ic.connector && !ic.cap && ( typed ? ic.pads[b].power && ic.pads.size() >= 3 : ic.pads.size() >= 4 ) )
                        ics[q].push_back( { q, b } );
                }

                if( !ics.empty() )
                    break;
            }

            if( ics.empty() )
                continue;     // (the affinity it has stays)

            for( auto& [q, pins] : ics )
            {
                auto area = [&, part = q]( const PIN& a )
                { return (double) m_parts[part].pads[a.pad].box.GetWidth() * m_parts[part].pads[a.pad].box.GetHeight(); };

                double least = std::numeric_limits<double>::max();

                for( const PIN& a : pins )
                    least = std::min( least, area( a ) );

                std::erase_if( pins, [&]( const PIN& a ) { return area( a ) >= 4 * least; } );
            }

            std::map<int, int> count;     // caps per IC

            // the parts a near rule keeps the cap at: only their pins are for it, and none when
            // they are not on this net (the rule places it then, not a pin elsewhere)
            auto mayTake = [&]( int aCap, int aIc )
            {
                bool ruled = false;

                for( const NEAR_RULE& rule : m_opt.nearRules )
                {
                    if( !rule.pins.empty() || std::find( rule.parts.begin(), rule.parts.end(), aCap ) == rule.parts.end() )
                        continue;

                    for( int other : rule.parts )
                    {
                        if( other == aIc )
                            return true;

                        ruled = ruled || ( other != aCap && m_parts[other].pads.size() >= 3 );
                    }
                }

                return !ruled;
            };

            // those on the board already keep the pin they are nearest to: fixed ones, then the
            // ones that may move (another run improves the layout, it does not deal them anew)
            std::vector<std::pair<int, int>> todo;

            auto settle = [&]( std::pair<int, int> aCap )
            {
                PIN*   best = nullptr;
                double bestD = 0;

                for( auto& [q, pins] : ics )
                {
                    if( !mayTake( aCap.first, q ) )
                        continue;

                    for( PIN& a : pins )
                    {
                        // a pin that has one already: 3 mm the farther
                        const double d = ( VECTOR2D( padPos( aCap.first, aCap.second ) ) - VECTOR2D( padPos( q, a.pad ) ) ).EuclideanNorm()
                                         + 3e6 * a.used;

                        if( !best || d < bestD )
                        {
                            best = &a;
                            bestD = d;
                        }
                    }
                }

                return std::pair( best, bestD );
            };

            auto give = [&]( std::pair<int, int> aCap, PIN& aPin )
            {
                aPin.used++;
                count[aPin.part]++;
                WORK& w = m_work[aCap.first];

                if( !m_parts[aCap.first].movable )
                    return;

                w.affPart = aPin.part;
                w.affPad = aCap.second;
                w.affOther = aPin.pad;
                w.decap = true;
            };

            // a near rule named its pin: that one is taken
            for( const auto& c : caps )
            {
                const WORK& w = m_work[c.first];

                if( !w.decap )
                    continue;

                if( auto ic = ics.find( w.affPart ); ic != ics.end() )
                {
                    for( PIN& a : ic->second )
                        a.used += a.pad == w.affOther;

                    count[w.affPart]++;
                }
            }

            for( const bool fixed : { true, false } )
            {
                for( const auto& c : caps )
                {
                    const PART& p = m_parts[c.first];

                    if( p.movable == fixed || m_work[c.first].decap )
                        continue;

                    const bool on = insideFor( c.first, p.pos, p.rot );
                    auto [pin, d] = settle( c );

                    // near an IC that is on the board too: within its size, or it is no layout yet
                    if( on && pin && d < 5e6 && insideFor( pin->part, m_parts[pin->part].pos, m_parts[pin->part].rot ) )
                        give( c, *pin );
                    else if( !fixed )
                        todo.push_back( c );
                }
            }

            std::stable_sort( todo.begin(), todo.end(),
                              [&]( const auto& a, const auto& b )
                              {
                                  return m_work[a.first].box[0].GetArea() < m_work[b.first].box[0].GetArea();
                              } );

            for( const auto& c : todo )
            {
                const int group = m_parts[c.first].group;
                const bool own = group >= 0 && std::any_of( ics.begin(), ics.end(), [&]( const auto& e )
                                                            { return m_parts[e.first].group == group && mayTake( c.first, e.first ); } );
                int        ic = -1;
                double     share = 0;

                for( const auto& [q, pins] : ics )
                {
                    if( ( own && m_parts[q].group != group ) || !mayTake( c.first, q ) )
                        continue;

                    const double s = (double) count[q] / pins.size();

                    if( ic < 0 || s < share || ( s == share && pins.size() > ics[ic].size() ) )
                    {
                        ic = q;
                        share = s;
                    }
                }

                if( ic < 0 )
                {
                    m_work[c.first].affPart = -1;     // the near rule alone says where
                    continue;
                }

                std::vector<PIN>& pins = ics[ic];
                const BOX2I&      cu = m_work[ic].cu[0];
                int               least = std::numeric_limits<int>::max();
                PIN*              best = nullptr;
                double            bestScore = 0;

                for( const PIN& a : pins )
                    least = std::min( least, a.used );

                for( PIN& a : pins )
                {
                    if( a.used != least )
                        continue;

                    const VECTOR2I at = m_work[ic].pad[0][a.pad];
                    double score = -(double) std::min( { at.x - cu.GetLeft(), cu.GetRight() - at.x, at.y - cu.GetTop(),
                                                         cu.GetBottom() - at.y } );
                    double apart = std::numeric_limits<double>::max();

                    for( const PIN& other : pins )
                    {
                        if( &other != &a && other.used > least )
                            apart = std::min( apart, ( VECTOR2D( at ) - VECTOR2D( m_work[ic].pad[0][other.pad] ) ).EuclideanNorm() );
                    }

                    if( apart < std::numeric_limits<double>::max() )
                        score += apart;

                    if( !best || score > bestScore )
                    {
                        best = &a;
                        bestScore = score;
                    }
                }

                give( c, *best );
            }
        }
    }

    /// A near rule with a pin ties the small parts in it to that pin, whatever was worked out.
    void pinRules()
    {
        for( const NEAR_RULE& rule : m_opt.nearRules )
        {
            if( rule.pins.size() != rule.parts.size() )
                continue;

            for( size_t a = 0; a < rule.parts.size(); ++a )
            {
                const int i = rule.parts[a];

                if( !rule.pins[a].empty() || !m_parts[i].movable || m_parts[i].pads.size() > 3 )
                    continue;

                for( size_t b = 0; b < rule.parts.size(); ++b )
                {
                    if( rule.pins[b].empty() )
                        continue;

                    const int j = rule.parts[b], pad = rule.pins[b].front();

                    for( size_t k = 0; k < m_parts[i].pads.size(); ++k )
                    {
                        if( m_parts[i].pads[k].net >= 0 && m_parts[i].pads[k].net == m_parts[j].pads[pad].net )
                        {
                            m_work[i].affPart = j;
                            m_work[i].affPad = (int) k;
                            m_work[i].affOther = pad;
                            m_work[i].decap = m_work[i].decap || m_parts[i].cap;
                        }
                    }
                }
            }
        }
    }

    /// The points a near rule measures from on its part number a, against part number b: the pads
    /// given, else (the other has pins) its pads on their net, else none: its centre
    std::vector<int> nearPads( const NEAR_RULE& aRule, size_t a, size_t b ) const
    {
        if( aRule.pins.size() != aRule.parts.size() )
            return {};

        if( !aRule.pins[a].empty() )
            return aRule.pins[a];

        std::vector<int> out;

        if( !aRule.pins[b].empty() )
        {
            const int   net = m_parts[aRule.parts[b]].pads[aRule.pins[b].front()].net;
            const PART& p = m_parts[aRule.parts[a]];

            for( size_t k = 0; k < p.pads.size(); ++k )
            {
                if( net >= 0 && p.pads[k].net == net )
                    out.push_back( (int) k );
            }
        }

        return out;
    }

    /// Whether the rule says something about its parts a and b: with pins, one of them has to have one
    static bool nearCounts( const NEAR_RULE& aRule, size_t a, size_t b )
    {
        return aRule.pins.size() != aRule.parts.size() || !aRule.pins[a].empty() || !aRule.pins[b].empty();
    }

    /// The distance a near rule means between its parts a and b as they are now (nm), and between
    /// which points
    double nearDist( const NEAR_RULE& aRule, size_t a, size_t b, VECTOR2D* aFrom = nullptr, VECTOR2D* aTo = nullptr ) const
    {
        const int i = aRule.parts[a], j = aRule.parts[b];

        auto points = [&]( int aPart, const std::vector<int>& aPads )
        {
            std::vector<VECTOR2D> out;

            for( int k : aPads )
                out.push_back( VECTOR2D( padPos( aPart, k ) ) );

            if( out.empty() )
                out.push_back( nearCentre( aPart ) );

            return out;
        };

        double best = std::numeric_limits<double>::max();

        for( const VECTOR2D& p : points( i, nearPads( aRule, a, b ) ) )
        {
            for( const VECTOR2D& q : points( j, nearPads( aRule, b, a ) ) )
            {
                if( const double d = ( p - q ).EuclideanNorm(); d < best )
                {
                    best = d;

                    if( aFrom )
                        *aFrom = p;

                    if( aTo )
                        *aTo = q;
                }
            }
        }

        return best;
    }

    /// The anchor of the rule's part a, turned to aRot, that puts its point on part b's
    VECTOR2D nearAim( const NEAR_RULE& aRule, size_t a, size_t b, int aRot ) const
    {
        const int              i = aRule.parts[a];
        const std::vector<int> mine = nearPads( aRule, a, b );
        VECTOR2D               to = nearCentre( aRule.parts[b] );
        const int              k = at( m_parts[i], aRot );

        if( aRule.pins.size() == aRule.parts.size() )
            nearDist( aRule, a, b, nullptr, &to );

        return to - ( mine.empty() ? VECTOR2D( m_work[i].cu[k].Centre() ) : VECTOR2D( m_work[i].pad[k][mine.front()] ) );
    }

    /// Why part a of the rule is no nearer to b (beta.25): how near it could be with no other part
    /// there, and which parts are; the room kept round a fine-pitch IC, the bottom side.
    std::string whyFar( const NEAR_RULE& aRule, size_t a, size_t b )
    {
        if( !m_parts[aRule.parts[a]].movable )
            std::swap( a, b );

        const int i = aRule.parts[a], j = aRule.parts[b];

        if( !m_parts[i].movable )
            return "; both stay where they are";

        PART&          p = m_parts[i];
        const VECTOR2I keepPos = p.pos;
        const int      keepRot = p.rot;
        double         least = std::numeric_limits<double>::max();
        VECTOR2I       bestPos;
        int            bestRot = keepRot;

        m_onlyPart = j;

        for( int rot = 0; rot < 4; ++rot )
        {
            VECTOR2I spot;

            if( ( p.fixedRot >= 0 && rot != ( p.fixedRot & 3 ) ) || ( !m_opt.rotate && rot != keepRot ) )
                continue;

            const VECTOR2D aim = nearAim( aRule, a, b, rot );

            if( !nearestLegal( i, ruleTarget( i, VECTOR2I( KiROUND( aim.x ), KiROUND( aim.y ) ), rot ), rot, spot ) )
                continue;

            p.pos = spot;
            p.rot = rot;

            if( const double d = nearDist( aRule, a, b ); d < least )
            {
                least = d;
                bestPos = spot;
                bestRot = rot;
            }

            p.pos = keepPos;
            p.rot = keepRot;
        }

        std::string out;
        char        buf[96];

        if( least < std::numeric_limits<double>::max() )
        {
            std::vector<std::string> there;

            for( size_t k = 0; k < m_parts.size(); ++k )
            {
                m_onlyPart = (int) k;

                if( (int) k != i && (int) k != j && m_work[k].placed && !free( i, bestPos, bestRot ) )
                    there.push_back( m_parts[k].ref );
            }

            if( least > aRule.maxDist + 1000 )
                snprintf( buf, sizeof( buf ), "; %.1f mm is the least that fits here", least / 1e6 );
            else
                snprintf( buf, sizeof( buf ), "; %.1f mm fits there but for", least / 1e6 );

            out = buf;

            if( least <= aRule.maxDist + 1000 )
            {
                for( size_t k = 0; k < there.size() && k < 4; ++k )
                    out += ( k ? ", " : " " ) + there[k];

                if( there.empty() )
                    out = "; pulled away by its other connections";
                else if( there.size() > 4 )
                    out += " +" + std::to_string( there.size() - 4 );
            }
        }

        m_onlyPart = -1;

        for( int q : { i, j } )
        {
            if( m_parts[q].escape > 0 && least > aRule.maxDist + 1000 )
            {
                snprintf( buf, sizeof( buf ), " (%.2f mm kept free round %s: escape_room)", m_parts[q].escape / 1e6, m_parts[q].ref.c_str() );
                out += buf;
            }
        }

        if( p.cap && !p.tht && !p.canFlip && !p.back && !m_opt.backSatellites && least > aRule.maxDist + 1000 )
            out += "; under the pin it could be nearer: back_decaps=true";

        if( aRule.pins.size() != aRule.parts.size() )
            out += "; measured between the parts' centres (\"" + m_parts[j].ref + ".<pin>\" in refs: to that pin)";

        return out;
    }

    /// What the starts are compared by, mm: wire length, crossings, the decoupling distances (twice: they are
    /// what the caps are there for) and what the near rules are missed by
    double score()
    {
        double total = hpwl();

        if( m_opt.crossWeight > 0 )
        {
            refreshEdges();
            total += m_opt.crossWeight * crossings() / 1e6;
        }

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const WORK& w = m_work[i];

            if( w.decap && w.placed && m_work[w.affPart].placed )
                total += 2.0 * ( VECTOR2D( padPos( (int) i, w.affPad ) ) - VECTOR2D( padPos( w.affPart, w.affOther ) ) ).EuclideanNorm() / 1e6;
        }

        for( const NEAR_RULE& rule : m_opt.nearRules )
        {
            for( size_t a = 0; a < rule.parts.size(); ++a )
            {
                for( size_t b = a + 1; b < rule.parts.size(); ++b )
                {
                    if( nearCounts( rule, a, b ) && m_work[rule.parts[a]].placed && m_work[rule.parts[b]].placed )
                        total += 10.0 * std::max( 0.0, nearDist( rule, a, b ) - rule.maxDist ) / 1e6;
                }
            }
        }

        return total;
    }

    /// The parts as they are make a placement to compare with: every movable one on the board,
    /// their courtyards not overlapping (OPTIONS::startOverlaps, from the real shapes), and no
    /// agent rule to meet (the start may break them). Tracks are not looked at: a routed board's
    /// parts sit on their own tracks.
    bool startUsable() const
    {
        if( !m_opt.nearRules.empty() || m_opt.startOverlaps )
            return false;

        bool any = false;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const PART& p = m_parts[i];

            if( !p.movable )
                continue;

            any = true;

            // its centre inside the outline: a hand placement may go closer to the edge than
            // auto_place would, a mounting hole's courtyard may reach past it
            if( p.edgeSide >= 0 || p.hasRegion || p.fixedRot >= 0
                || !m_outline.Contains( boxAt( (int) i, p.pos, p.rot ).Centre() ) )
            {
                return false;
            }
        }

        return any;
    }

    RESULT Run( bool aRefine = true )
    {
        RESULT res;
        res.hpwlBefore = hpwl();
        res.scoreBefore = score();

        for( size_t i = 0; i < m_parts.size(); ++i )
            m_newcomer[i] = m_parts[i].movable && !insideFor( (int) i, m_parts[i].pos, m_parts[i].rot );

        m_startPos.resize( m_parts.size() );
        m_startRot.resize( m_parts.size() );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            m_startPos[i] = m_parts[i].pos;
            m_startRot[i] = m_parts[i].rot;
        }

        res.mixedBefore = mixed();
        res.satBefore = satelliteDistance( true, &res.satellites );
        res.startUsable = startUsable();

        if( m_opt.measureOnly )
        {
            res.hpwlAfter = res.hpwlBefore;
            res.mixed = res.mixedBefore;
            res.satAfter = res.satBefore;
            return res;
        }

        blocks();
        global();
        legalize( res );

        if( cancelled() )
        {
            res.cancelled = true;
            return res;
        }

        // Another start that got here with the same layout ends with the same result: only one
        // of them goes on (parts already on the board: the starts differ little).
        if( m_claim && !m_claim( fingerprint() ) )
        {
            m_duplicate = true;
            return res;
        }

        // Improve until a pass gains less than 0.1 % or the time is up. Every part keeps a
        // legal spot throughout, so stopping anywhere leaves a valid placement.
        m_limited = m_hasDeadline;
        double cost = totalCost();

        if( m_opt.progress )
            m_opt.progress->improving = true;

        for( int pass = 0; aRefine && pass < m_opt.refinePasses; ++pass )
        {
            if( expired() )
                break;

            bool improved = refine();
            res.refinePasses++;

            if( m_opt.progress )
                raise( m_opt.progress->passes, res.refinePasses );

            if( !improved || expired() )
                break;

            double now = totalCost();

            if( cost - now < 1e-3 * std::abs( cost ) )
                break;

            cost = now;
        }

        res.timedOut = m_late && !cancelled();
        m_limited = false;

        if( cancelled() )
        {
            res.cancelled = true;
            return res;
        }

        centre();
        res.mixed = mixed();

        for( const NEAR_RULE& rule : m_opt.nearRules )
        {
            for( size_t a = 0; a < rule.parts.size(); ++a )
            {
                for( size_t b = a + 1; b < rule.parts.size(); ++b )
                {
                    int i = rule.parts[a], j = rule.parts[b];

                    if( !m_work[i].placed || !m_work[j].placed || !nearCounts( rule, a, b ) )
                        continue;

                    double d = nearDist( rule, a, b );

                    if( d > rule.maxDist + 1000 )
                    {
                        // a pin given: the rule's own word for it ("U1.17")
                        auto name = [&]( size_t k ) -> std::string
                        {
                            const bool pinned = k < rule.pins.size() && !rule.pins[k].empty();
                            return pinned && k < rule.names.size() ? rule.names[k] : m_parts[rule.parts[k]].ref;
                        };

                        char buf[64];
                        snprintf( buf, sizeof( buf ), ": %.1f mm apart (max %.1f)", d / 1e6, rule.maxDist / 1e6 );
                        res.violations.push_back( name( a ) + " " + name( b ) + buf + whyFar( rule, a, b ) );
                    }
                }
            }
        }
        res.satAfter = satelliteDistance( false, &res.satellites );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_parts[i].movable && m_work[i].placed && m_parts[i].back )
                res.onBack++;

            if( m_parts[i].movable && m_work[i].placed && m_parts[i].back != m_work[i].startBack )
                res.flipped++;
        }

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_parts[i].movable && m_work[i].placed )
                res.moved++;
        }

        res.hpwlAfter = hpwl();
        res.score = score();

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const WORK& w = m_work[i];

            if( w.decap && w.placed && m_work[w.affPart].placed )
                res.decaps.push_back( { (int) i, w.affPart, w.affOther,
                                        ( VECTOR2D( padPos( (int) i, w.affPad ) ) - VECTOR2D( padPos( w.affPart, w.affOther ) ) ).EuclideanNorm() / 1e6,
                                        m_parts[w.affPart].pads[w.affOther].power } );
        }

        std::stable_sort( res.decaps.begin(), res.decaps.end(), []( const auto& a, const auto& b ) { return a.dist > b.dist; } );
        return res;
    }

    /// Stop improving at aDeadline; aClaim(layout) is false when another start has that layout
    void Limit( std::chrono::steady_clock::time_point aDeadline, bool aHasDeadline,
                std::function<bool( uint64_t )> aClaim )
    {
        m_deadline = aDeadline;
        m_hasDeadline = aHasDeadline;
        m_claim = std::move( aClaim );
    }

    bool Duplicate() const { return m_duplicate; }

    double hpwl() const
    {
        double total = 0;

        for( int n = 0; n < m_netCount; ++n )
            total += netHpwl( n );

        return total / 1e6;
    }

private:
    /// Out of time (only while improving: placing every part is never cut short)
    bool expired() const
    {
        if( cancelled() )
            return true;

        if( !m_limited )
            return false;

        if( !m_late && std::chrono::steady_clock::now() >= m_deadline )
            m_late = true;

        return m_late;
    }

    bool cancelled() const { return m_opt.progress && m_opt.progress->cancel.load( std::memory_order_relaxed ); }

    /// aCounter = max( aCounter, aValue ): the starts run side by side, report the furthest
    static void raise( std::atomic<int>& aCounter, int aValue )
    {
        int now = aCounter.load();

        while( now < aValue && !aCounter.compare_exchange_weak( now, aValue ) )
        {
        }
    }

    /// What refine() lowers, summed over the placed movable parts
    double totalCost()
    {
        refreshBlocks();
        refreshEdges();
        double total = 0;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const PART& p = m_parts[i];

            if( p.movable && m_work[i].placed )
                total += localCost( (int) i ) + crossCost( (int) i ) + ( p.back && p.canFlip ? m_opt.backPenalty : 0 );
        }

        return total;
    }

    /// The layout of the movable parts (FNV-1a)
    uint64_t fingerprint() const
    {
        uint64_t h = 1469598103934665603ULL;

        auto mix = [&]( int64_t v )
        {
            for( int k = 0; k < 8; ++k, v >>= 8 )
            {
                h ^= (uint64_t) ( v & 0xff );
                h *= 1099511628211ULL;
            }
        };

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const PART& p = m_parts[i];

            if( !p.movable )
                continue;

            mix( m_work[i].placed ? 1 : 0 );
            mix( p.pos.x );
            mix( p.pos.y );
            mix( p.rot + ( p.back ? 4 : 0 ) );
        }

        return h;
    }

    VECTOR2I padPos( int aPart, int aPad ) const
    {
        const PART& p = m_parts[aPart];
        return p.pos + m_work[aPart].pad[at( p, p.rot )][aPad];
    }

    BOX2I boxAt( int aPart, const VECTOR2I& aPos, int aRot ) const
    {
        BOX2I b = m_work[aPart].box[at( m_parts[aPart], aRot )];
        b.Move( aPos );
        return b;
    }

    BOX2I cuAt( int aPart, const VECTOR2I& aPos, int aRot ) const
    {
        BOX2I b = m_work[aPart].cu[at( m_parts[aPart], aRot )];
        b.Move( aPos );
        return b;
    }

    double netHpwl( int aNet ) const
    {
        const auto& pads = m_netPads[aNet];

        if( pads.size() < 2 )
            return 0;

        BOX2I box( padPos( pads[0].first, pads[0].second ), VECTOR2I( 0, 0 ) );

        for( auto [q, b] : pads )
            box.Merge( padPos( q, b ) );

        return (double) box.GetWidth() + box.GetHeight();
    }

    /// What moving part i cares about: weighted half-perimeters of its nets + its affinity.
    double localCost( int i ) const
    {
        double           cost = 0;
        std::vector<int> nets;

        for( const PAD& pad : m_parts[i].pads )
        {
            if( pad.net >= 0 && std::find( nets.begin(), nets.end(), pad.net ) == nets.end() )
                nets.push_back( pad.net );
        }

        for( int n : nets )
            cost += ( m_weight[n] > 0 ? 1.0 : 0.05 ) * netHpwl( n );

        const WORK& w = m_work[i];

        if( w.affPart >= 0 )
            cost += pull( i ) * ( padPos( i, w.affPad ) - padPos( w.affPart, w.affOther ) ).EuclideanNorm();

        // what pulls other passives to this part
        for( int j : m_satellites[i] )
            cost += pull( j ) * ( padPos( j, m_work[j].affPad ) - padPos( i, m_work[j].affOther ) ).EuclideanNorm();

        // near rules: every mm beyond the limit costs like 10 mm of wire
        cost += 10.0 * nearExcess( i );

        VECTOR2D bc;

        // (a decoupling cap belongs at its pin, wherever its block's middle is)
        if( !w.decap && blockCentre( i, bc ) )
            cost += m_softWeight * ( VECTOR2D( boxAt( i, m_parts[i].pos, m_parts[i].rot ).Centre() ) - bc ).EuclideanNorm();

        return cost;
    }

    /// The straight connections of a net: its pads' shortest tree (Prim). Nets that reach all over
    /// the board (no weight: a pour's) and big ones have none, and decoupling caps are not on it:
    /// they sit at (or under) their pin, whatever a straight line to them crosses.
    void netEdges( int aNet, std::vector<EDGE>& aOut ) const
    {
        aOut.clear();

        if( m_weight[aNet] <= 0 )
            return;

        VECTOR2I pos[MAX_TREE];
        size_t   n = 0;

        for( auto [part, pad] : m_netPads[aNet] )
        {
            if( m_work[part].decap )
                continue;

            if( n == MAX_TREE )
                return;

            pos[n++] = padPos( part, pad );
        }

        if( n < 2 )
            return;

        double   dist[MAX_TREE];
        size_t   from[MAX_TREE];
        bool     in[MAX_TREE] = {};

        for( size_t k = 0; k < n; ++k )
        {
            dist[k] = std::numeric_limits<double>::max();
            from[k] = 0;
        }

        size_t last = 0;
        in[0] = true;

        for( size_t step = 1; step < n; ++step )
        {
            size_t next = n;

            for( size_t k = 0; k < n; ++k )
            {
                if( in[k] )
                    continue;

                const double d = ( VECTOR2D( pos[k] ) - VECTOR2D( pos[last] ) ).EuclideanNorm();

                if( d < dist[k] )
                {
                    dist[k] = d;
                    from[k] = last;
                }

                if( next == n || dist[k] < dist[next] )
                    next = k;
            }

            in[next] = true;
            last = next;
            aOut.push_back( { pos[from[next]], pos[next] } );
        }
    }

    static bool crosses( const EDGE& a, const EDGE& b )
    {
        if( std::max( a.a.x, a.b.x ) < std::min( b.a.x, b.b.x ) || std::max( b.a.x, b.b.x ) < std::min( a.a.x, a.b.x )
            || std::max( a.a.y, a.b.y ) < std::min( b.a.y, b.b.y ) || std::max( b.a.y, b.b.y ) < std::min( a.a.y, a.b.y ) )
            return false;

        auto side = []( const VECTOR2I& o, const VECTOR2I& d, const VECTOR2I& q )
        {
            const int64_t c = (int64_t) ( d.x - o.x ) * ( q.y - o.y ) - (int64_t) ( d.y - o.y ) * ( q.x - o.x );
            return c > 0 ? 1 : c < 0 ? -1 : 0;
        };

        return side( a.a, a.b, b.a ) * side( a.a, a.b, b.b ) < 0 && side( b.a, b.b, a.a ) * side( b.a, b.b, a.b ) < 0;
    }

    void refreshEdges( int aPart = -1 )
    {
        if( m_opt.crossWeight <= 0 )
            return;

        m_edges.resize( m_netCount );
        m_own.resize( m_netCount, 0 );

        if( aPart < 0 )
        {
            for( int n = 0; n < m_netCount; ++n )
                netEdges( n, m_edges[n] );
        }
        else
        {
            for( const PAD& pad : m_parts[aPart].pads )
            {
                if( pad.net >= 0 )
                    netEdges( pad.net, m_edges[pad.net] );
            }
        }

        m_flat.clear();

        for( int n = 0; n < m_netCount; ++n )
        {
            for( const EDGE& e : m_edges[n] )
            {
                m_flat.push_back( { std::min( e.a.x, e.b.x ), std::max( e.a.x, e.b.x ),
                                    std::min( e.a.y, e.b.y ), std::max( e.a.y, e.b.y ), n, e } );
            }
        }
    }

    int crossings() const
    {
        int count = 0;

        for( int n = 0; n < m_netCount; ++n )
        {
            for( int o = n + 1; o < m_netCount; ++o )
            {
                for( const EDGE& a : m_edges[n] )
                {
                    for( const EDGE& b : m_edges[o] )
                        count += crosses( a, b );
                }
            }
        }

        return count;
    }

    /// What the straight connections of part i (and j) cross, weighed; the other nets' from m_edges.
    /// Not a decoupling cap's: it belongs at its pin, whatever crosses there.
    double crossCost( int i, int j = -1 ) const
    {
        if( m_opt.crossWeight <= 0 )
            return 0;

        std::vector<int> nets;

        for( int part : { i, j } )
        {
            if( part < 0 || m_work[part].decap )
                continue;

            for( size_t k = 0; k < m_parts[part].pads.size(); ++k )
            {
                const int n = m_parts[part].pads[k].net;

                if( n >= 0 && std::find( nets.begin(), nets.end(), n ) == nets.end() )
                    nets.push_back( n );
            }
        }

        ++m_ownNow;
        m_mine.clear();

        for( int n : nets )
        {
            m_own[n] = m_ownNow;
            netEdges( n, m_tree );

            for( const EDGE& edge : m_tree )
                m_mine.push_back( { n, edge } );
        }

        int count = 0;

        for( size_t k = 0; k < m_mine.size(); ++k )
        {
            const EDGE& a = m_mine[k].second;
            const int   x0 = std::min( a.a.x, a.b.x ), x1 = std::max( a.a.x, a.b.x );
            const int   y0 = std::min( a.a.y, a.b.y ), y1 = std::max( a.a.y, a.b.y );

            for( const FLAT_EDGE& f : m_flat )
            {
                if( ( f.x0 <= x1 ) & ( x0 <= f.x1 ) & ( f.y0 <= y1 ) & ( y0 <= f.y1 ) )
                    count += m_own[f.net] != m_ownNow && crosses( a, f.edge );
            }

            for( size_t l = k + 1; l < m_mine.size(); ++l )
                count += m_mine[l].first != m_mine[k].first && crosses( a, m_mine[l].second );
        }

        return m_opt.crossWeight * count;
    }

    /// By how much part i misses its near rules, nm in all
    double nearExcess( int i ) const
    {
        double total = 0;

        for( int r : m_nearOf[i] )
        {
            const NEAR_RULE& rule = m_opt.nearRules[r];
            const size_t     me = std::find( rule.parts.begin(), rule.parts.end(), i ) - rule.parts.begin();

            for( size_t o = 0; o < rule.parts.size(); ++o )
            {
                if( o != me && m_work[rule.parts[o]].placed && nearCounts( rule, me, o ) )
                    total += std::max( 0.0, nearDist( rule, me, o ) - rule.maxDist );
            }
        }

        return total;
    }

    /// How much a small passive's distance to its pin weighs against wire length
    double pull( int i ) const { return m_work[i].decap ? 4.0 : 2.0; }

    /// Weighted centre of what part i connects to, as an anchor position for rotation aRot.
    bool pullPoint( int i, int aRot, VECTOR2I& aOut ) const
    {
        double      sx = 0, sy = 0, sw = 0;
        const PART& p = m_parts[i];

        // a decoupling cap: its pin alone (its supply net reaches all over the board)
        const bool pinOnly = m_work[i].decap && m_work[m_work[i].affPart].placed;

        for( size_t k = 0; k < p.pads.size(); ++k )
        {
            int n = p.pads[k].net;

            if( n < 0 || m_weight[n] <= 0 || pinOnly )
                continue;

            for( auto [q, b] : m_netPads[n] )
            {
                if( q == i || !m_work[q].placed )
                    continue;

                VECTOR2I want = padPos( q, b ) - m_work[i].pad[at( p, aRot )][k];
                sx += m_weight[n] * want.x;
                sy += m_weight[n] * want.y;
                sw += m_weight[n];
            }
        }

        const WORK& w = m_work[i];

        if( w.affPart >= 0 && m_work[w.affPart].placed )
        {
            VECTOR2I want = padPos( w.affPart, w.affOther ) - w.pad[at( p, aRot )][w.affPad];
            sx += 2.0 * want.x;
            sy += 2.0 * want.y;
            sw += 2.0;
        }

        // near rules: towards the other parts of the rule
        for( int r : m_nearOf[i] )
        {
            const NEAR_RULE& rule = m_opt.nearRules[r];
            const size_t     me = std::find( rule.parts.begin(), rule.parts.end(), i ) - rule.parts.begin();

            for( size_t o = 0; o < rule.parts.size(); ++o )
            {
                if( o == me || !m_work[rule.parts[o]].placed || !nearCounts( rule, me, o ) )
                    continue;

                VECTOR2D want = nearAim( rule, me, o, aRot );
                sx += 3.0 * want.x;
                sy += 3.0 * want.y;
                sw += 3.0;
            }
        }

        VECTOR2D bc;

        if( !pinOnly && blockCentre( i, bc ) )
        {
            VECTOR2D want = bc - VECTOR2D( m_work[i].box[at( p, aRot )].Centre() );
            sx += m_softWeight * want.x;
            sy += m_softWeight * want.y;
            sw += m_softWeight;
        }

        if( sw <= 0 )
            return false;

        aOut = VECTOR2I( KiROUND( sx / sw ), KiROUND( sy / sw ) );
        return true;
    }

    /// Mean distance, mm, from the movable small passives' pad to the IC pin they belong to
    /// (aOnBoard: only those already on the board, for the "before").
    double satelliteDistance( bool aOnBoard, int* aCount ) const
    {
        double sum = 0;
        int    n = 0;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            const WORK& w = m_work[i];

            if( !m_parts[i].movable || w.affPart < 0 )
                continue;

            auto on = [&]( int k )
            {
                return m_outline.Contains( boxAt( k, m_parts[k].pos, m_parts[k].rot ).Centre() );
            };

            if( aOnBoard ? !( on( (int) i ) && on( w.affPart ) ) : !( w.placed && m_work[w.affPart].placed ) )
                continue;

            sum += ( VECTOR2D( padPos( (int) i, w.affPad ) ) - VECTOR2D( padPos( w.affPart, w.affOther ) ) ).EuclideanNorm();
            n++;
        }

        if( aCount )
            *aCount = n;

        return n ? sum / n / 1e6 : 0;
    }

    /// Placed parts in a block whose nearest neighbour (courtyard gap) is in another block.
    int mixed() const
    {
        std::vector<int>   on;
        std::vector<BOX2I> box( m_parts.size() );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            box[i] = boxAt( (int) i, m_parts[i].pos, m_parts[i].rot );

            // on the board: its centre (silk of big parts may stick out of the outline)
            if( m_parts[i].group >= 0 && m_outline.Contains( box[i].Centre() ) )
                on.push_back( (int) i );
        }

        auto gap = [&]( const BOX2I& a, const BOX2I& b )
        {
            double dx = std::max<double>( 0, std::max( a.GetLeft() - b.GetRight(), b.GetLeft() - a.GetRight() ) );
            double dy = std::max<double>( 0, std::max( a.GetTop() - b.GetBottom(), b.GetTop() - a.GetBottom() ) );
            return std::hypot( dx, dy );
        };

        int count = 0;

        for( int i : on )
        {
            int    best = -1;
            double bd = std::numeric_limits<double>::max();

            for( int j : on )
            {
                if( j == i || m_parts[j].back != m_parts[i].back )
                    continue;

                double d = gap( box[i], box[j] );

                if( d < bd )
                {
                    bd = d;
                    best = j;
                }
            }

            if( best >= 0 && m_parts[best].group != m_parts[i].group )
                count++;
        }

        return count;
    }

    /// Soft blocks: the members' centres, taken once per pass (a pass moves parts one at a
    /// time; the block centre hardly moves meanwhile).
    void refreshBlocks()
    {
        if( !m_soft )
            return;

        m_blockSum.assign( m_members.size(), VECTOR2D( 0, 0 ) );
        m_blockN.assign( m_members.size(), 0 );
        m_cachedCentre.resize( m_parts.size() );

        for( size_t g = 0; g < m_members.size(); ++g )
        {
            for( int j : m_members[g] )
            {
                m_cachedCentre[j] = VECTOR2D( boxAt( j, m_parts[j].pos, m_parts[j].rot ).Centre() );

                if( m_work[j].placed )
                {
                    m_blockSum[g] += m_cachedCentre[j];
                    m_blockN[g]++;
                }
            }
        }
    }

    /// Centre of the other parts of part i's block (soft blocks), false when there are none.
    bool blockCentre( int i, VECTOR2D& aOut ) const
    {
        int g = m_parts[i].group;

        if( !m_soft || g < 0 || g >= (int) m_blockSum.size() )
            return false;

        VECTOR2D sum = m_blockSum[g];
        int      n = m_blockN[g];

        if( m_work[i].placed && n > 0 )
        {
            sum -= m_cachedCentre[i];
            n--;
        }

        if( n == 0 )
            return false;

        aOut = sum / n;
        return true;
    }

    /// Blocks: the members of each (soft pull to their centre), when there are two or more.
    void blocks()
    {
        const int G = m_opt.groups;

        if( G < 2 || m_opt.groupWeight <= 0 )
            return;

        m_members.assign( G, {} );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_parts[i].group >= 0 && m_parts[i].group < G )
                m_members[m_parts[i].group].push_back( (int) i );
        }

        m_soft = true;
    }

    /// A connector over the edge in rotation aRot: the side its opening faces (-1: not one).
    int overSide( int i, int aRot ) const
    {
        const PART& p = m_parts[i];
        return p.overhang && p.mouth >= 0 ? MouthAt( p.mouth, aRot ) : -1;
    }

    /// Where its board edge line is, on the axis of aSide (x for left / right, else y).
    int edgeLineAt( int i, const VECTOR2I& aPos, int aSide ) const
    {
        const int e = m_parts[i].edgeLine;

        switch( aSide )
        {
        case EDGE_LEFT:  return aPos.x - e;
        case EDGE_RIGHT: return aPos.x + e;
        case EDGE_TOP:   return aPos.y - e;
        default:         return aPos.y + e;
        }
    }

    /// The board's edge on aSide (its outline's box).
    int boardEdge( int aSide ) const
    {
        switch( aSide )
        {
        case EDGE_LEFT:  return m_area.GetLeft();
        case EDGE_RIGHT: return m_area.GetRight();
        case EDGE_TOP:   return m_area.GetTop();
        default:         return m_area.GetBottom();
        }
    }

    /// Part i at aPos / aRot inside the board, edge from the outline; a connector over the edge
    /// only up to its edge line on the side it faces (beyond it, it hangs over).
    bool insideFor( int i, const VECTOR2I& aPos, int aRot ) const
    {
        const int side = overSide( i, aRot );

        if( side < 0 )
            return insideBoard( boxAt( i, aPos, aRot ) );

        BOX2I     b = boxAt( i, aPos, aRot );
        b.Inflate( m_opt.edge );
        const int line = edgeLineAt( i, aPos, side );
        const int in = 10000;   // 10 um inside the edge: on it is not "inside" the outline
        VECTOR2I  o = b.GetOrigin(), e = b.GetEnd();

        switch( side )
        {
        case EDGE_LEFT:   o.x = line + in; break;
        case EDGE_RIGHT:  e.x = line - in; break;
        case EDGE_TOP:    o.y = line + in; break;
        default:          e.y = line - in; break;
        }

        if( o.x >= e.x || o.y >= e.y )
            return false;

        BOX2I cut( o, e - o );
        return insideBoard( cut, false );
    }

    bool insideBoard( const BOX2I& aBox, bool aInflate = true ) const
    {
        BOX2I b = aBox;

        if( aInflate )
            b.Inflate( m_opt.edge );

        const VECTOR2I corners[4] = { b.GetOrigin(), { b.GetRight(), b.GetTop() }, b.GetEnd(),
                                      { b.GetLeft(), b.GetBottom() } };

        for( const VECTOR2I& c : corners )
        {
            if( !m_outline.Contains( c ) )
                return false;
        }

        // a notch of the outline reaching into the box
        for( auto it = m_outline.CIterate(); it; ++it )
        {
            const VECTOR2I& v = *it;

            if( v.x > b.GetLeft() && v.x < b.GetRight() && v.y > b.GetTop() && v.y < b.GetBottom() )
                return false;
        }

        return true;
    }

    /// Part i at aPos / aRot: courtyard clear of the placed parts (+ spacing), pads clear of
    /// the obstacles (silk may go over board text).
    // A bucket grid over the board of the placed parts' boxes (courtyard and pads), so a
    // legality test looks at the neighbours only. A part's entry covers where it was when it
    // was entered: update it (bucketUpdate) when a part moves for good.
    static constexpr int BUCKET = 4000000;   // 4 mm

    void bucketRange( const BOX2I& aBox, int& x0, int& y0, int& x1, int& y1 ) const
    {
        auto cx = [&]( int v ) { return std::clamp( (int) ( ( (int64_t) v - m_bucketOrigin.x ) / BUCKET ), 0, m_bucketW - 1 ); };
        auto cy = [&]( int v ) { return std::clamp( (int) ( ( (int64_t) v - m_bucketOrigin.y ) / BUCKET ), 0, m_bucketH - 1 ); };
        x0 = cx( aBox.GetLeft() );
        x1 = cx( aBox.GetRight() );
        y0 = cy( aBox.GetTop() );
        y1 = cy( aBox.GetBottom() );
    }

    BOX2I footprintOf( int j ) const
    {
        BOX2I b = boxAt( j, m_parts[j].pos, m_parts[j].rot );
        b.Merge( cuAt( j, m_parts[j].pos, m_parts[j].rot ) );
        return b;
    }

    void bucketRemove( int j )
    {
        if( m_bucketAt[j].GetWidth() < 0 )
            return;

        int x0, y0, x1, y1;
        bucketRange( m_bucketAt[j], x0, y0, x1, y1 );

        for( int y = y0; y <= y1; ++y )
            for( int x = x0; x <= x1; ++x )
            {
                auto& v = m_buckets[y * m_bucketW + x];
                v.erase( std::remove( v.begin(), v.end(), j ), v.end() );
            }

        m_bucketAt[j] = BOX2I( VECTOR2I( 0, 0 ), VECTOR2I( -1, -1 ) );
    }

    void bucketUpdate( int j )
    {
        bucketRemove( j );

        if( !m_work[j].placed )
            return;

        BOX2I b = footprintOf( j );
        int   x0, y0, x1, y1;
        bucketRange( b, x0, y0, x1, y1 );

        for( int y = y0; y <= y1; ++y )
            for( int x = x0; x <= x1; ++x )
                m_buckets[y * m_bucketW + x].push_back( j );

        m_bucketAt[j] = b;
    }

    void bucketRebuild()
    {
        BOX2I all = m_area;
        all.Inflate( 100000000 );     // 100 mm round the board: parts sticking out
        m_bucketOrigin = all.GetOrigin();
        m_bucketW = std::max( 1, (int) ( all.GetWidth() / BUCKET ) + 1 );
        m_bucketH = std::max( 1, (int) ( all.GetHeight() / BUCKET ) + 1 );
        m_buckets.assign( (size_t) m_bucketW * m_bucketH, {} );
        m_bucketAt.assign( m_parts.size(), BOX2I( VECTOR2I( 0, 0 ), VECTOR2I( -1, -1 ) ) );
        m_stamp.assign( m_parts.size(), 0 );

        for( size_t j = 0; j < m_parts.size(); ++j )
            bucketUpdate( (int) j );
    }

    /// aFn( j ) for each part entered near aBox, once; stops when aFn returns false.
    template <typename F>
    void forNear( const BOX2I& aBox, F aFn ) const
    {
        int x0, y0, x1, y1;
        bucketRange( aBox, x0, y0, x1, y1 );
        ++m_stampNow;

        for( int y = y0; y <= y1; ++y )
            for( int x = x0; x <= x1; ++x )
                for( int j : m_buckets[y * m_bucketW + x] )
                {
                    if( m_stamp[j] == m_stampNow )
                        continue;

                    m_stamp[j] = m_stampNow;

                    if( !aFn( j ) )
                        return;
                }
    }

    bool free( int i, const VECTOR2I& aPos, int aRot ) const
    {
        // The parts that were in the way last: the search goes grid step by grid step, and the next
        // spot is mostly blocked by the same one (the answer is the same, only sooner)
        {
            BOX2I b = boxAt( i, aPos, aRot );
            b.Inflate( m_opt.spacing );

            for( int j : m_blockers )
            {
                if( j >= 0 && j != i && m_work[j].placed && ( m_onlyPart < 0 || j == m_onlyPart )
                    && m_parts[j].back == m_parts[i].back && b.Intersects( boxAt( j, m_parts[j].pos, m_parts[j].rot ) ) )
                {
                    met( j );
                    return false;
                }
            }
        }

        BOX2I b = boxAt( i, aPos, aRot );
        b.Inflate( m_opt.spacing );

        const PART& p = m_parts[i];
        const int   holeGap = std::max( m_opt.spacing, m_opt.holeClearance );

        BOX2I reach = b;
        reach.Inflate( std::max( { holeGap, m_maxHoleGap, m_maxEscape } ) );   // neighbours' holes, escape rings

        bool clear = true;

        forNear( reach, [&]( int j )
        {
            if( j == i || !m_work[j].placed || ( m_onlyPart >= 0 && j != m_onlyPart ) )
                return true;

            const PART& q = m_parts[j];

            const BOX2I qBox = boxAt( j, q.pos, q.rot );

            if( q.back == p.back && b.Intersects( qBox ) )
            {
                m_blockers[m_nextBlocker++ % std::size( m_blockers )] = j;
                met( j );
                clear = false;
                return false;
            }

            // a fine-pitch IC's escape ring (its pads' box grown by escape): no courtyard in it
            if( q.back == p.back && ( p.escape > 0 || q.escape > 0 ) )
            {
                auto ring = [&]( int aIc, const VECTOR2I& aPos, int aRot )
                {
                    BOX2I r = cuAt( aIc, aPos, aRot );
                    r.Inflate( m_parts[aIc].escape );
                    return r;
                };

                if( ( p.escape > 0 && ring( i, aPos, aRot ).Intersects( qBox ) )
                    || ( q.escape > 0 && ring( j, q.pos, q.rot ).Intersects( boxAt( i, aPos, aRot ) ) ) )
                {
                    met( j );
                    clear = false;
                    return false;
                }
            }

            if( !q.tht && !p.tht )
                return true;

            // Through-hole pins stick out on the other side (no part body over them) and the
            // holes want their clearance from every pad on both sides.
            const int gap = std::max( { holeGap, p.holeGap, q.holeGap } );

            auto holesHit = [&]( int aHoles, const VECTOR2I& aHPos, int aHRot, const BOX2I& aBody, int aPads,
                                 const VECTOR2I& aPPos, int aPRot, bool aOtherSide )
            {
                BOX2I padsCu = cuAt( aPads, aPPos, aPRot );
                padsCu.Inflate( gap );

                for( BOX2I h : m_work[aHoles].holeBox[at( m_parts[aHoles], aHRot )] )
                {
                    h.Move( aHPos );

                    if( aOtherSide && h.Intersects( aBody ) )
                        return true;

                    BOX2I hg = h;
                    hg.Inflate( gap );

                    if( !hg.Intersects( padsCu ) )
                        continue;

                    for( BOX2I pb : m_work[aPads].padBox[at( m_parts[aPads], aPRot )] )
                    {
                        pb.Move( aPPos );

                        if( hg.Intersects( pb ) )
                            return true;
                    }
                }

                return false;
            };

            const bool otherSide = q.back != p.back;

            if( q.tht && holesHit( j, q.pos, q.rot, b, i, aPos, aRot, otherSide ) )
                clear = false;
            else if( p.tht && holesHit( i, aPos, aRot, qBox, j, q.pos, q.rot, otherSide ) )
                clear = false;

            if( !clear )
                met( j );

            return clear;
        } );

        return clear && clearOfObstacles( i, aPos, aRot );
    }

    bool clearOfObstacles( int i, const VECTOR2I& aPos, int aRot ) const
    {
        if( !m_opt.obstacles.empty() )
        {
            BOX2I cu = cuAt( i, aPos, aRot );
            BOX2I roomy = cu;       // with room for a track out of each pad (tracks / vias only)
            roomy.Inflate( m_opt.trackRoom );
            const BOX2I body = boxAt( i, aPos, aRot );

            const PART& me = m_parts[i];
            const int   mine = me.tht ? ( OBST_FRONT | OBST_BACK | OBST_INNER ) : me.back ? OBST_BACK : OBST_FRONT;
            const bool  layered = m_opt.obstacleLayers.size() == m_opt.obstacles.size();

            for( size_t k = 0; k < m_opt.obstacles.size(); ++k )
            {
                const int what = layered ? m_opt.obstacleLayers[k] : 0;

                if( layered && !( what & mine ) )
                    continue;

                // an area the agent keeps free: no part's courtyard in it
                if( what & OBST_BODY )
                {
                    if( body.Intersects( m_opt.obstacles[k] ) )
                    {
                        metKind( MET::KEEPOUT );
                        return false;
                    }

                    continue;
                }

                if( !( what & OBST_PADS ? roomy : cu ).Intersects( m_opt.obstacles[k] ) )
                    continue;

                // copper text and graphics: not under the part at all
                if( !layered || !( what & OBST_PADS ) )
                {
                    metKind( what & OBST_AREA ? MET::KEEPOUT : MET::DRAWING );
                    return false;
                }

                // a track: the box around all pads meets it, does a pad? (a track between the
                // rows of an IC's pins doesn't keep the IC out). With trackRoom, a pad also keeps
                // room for one more track beside it: a part dropped into a channel narrower than
                // that could be placed but not connected
                const int  obstNet = m_opt.obstacleNet.size() == m_opt.obstacles.size() ? m_opt.obstacleNet[k] : -1;
                const auto& boxes = m_work[i].padBox[at( me, aRot )];

                for( size_t n = 0; n < boxes.size(); ++n )
                {
                    BOX2I pb = boxes[n];
                    pb.Move( aPos );

                    if( obstNet < 0 || n >= me.pads.size() || me.pads[n].net != obstNet )
                        pb.Inflate( m_opt.trackRoom );

                    if( pb.Intersects( m_opt.obstacles[k] ) )
                    {
                        metKind( MET::TRACK );
                        return false;
                    }
                }
            }
        }

        return true;
    }

    /// Near rules measure between the parts' pad-box centres.
    VECTOR2D nearCentre( int i ) const
    {
        return VECTOR2D( cuAt( i, m_parts[i].pos, m_parts[i].rot ).Centre() );
    }

    /// Anchor for part i in rotation aRot that puts its centre on the centre of its near-rule
    /// partners already placed; false when there are none.
    bool nearTarget( int i, int aRot, VECTOR2I& aOut ) const
    {
        VECTOR2D sum( 0, 0 );
        int      n = 0;

        for( int r : m_nearOf[i] )
        {
            const NEAR_RULE& rule = m_opt.nearRules[r];
            const size_t     me = std::find( rule.parts.begin(), rule.parts.end(), i ) - rule.parts.begin();

            for( size_t o = 0; o < rule.parts.size(); ++o )
            {
                if( o != me && m_work[rule.parts[o]].placed && nearCounts( rule, me, o ) )
                {
                    sum += nearAim( rule, me, o, aRot );
                    n++;
                }
            }
        }

        if( !n )
            return false;

        VECTOR2D want = sum / n;
        aOut = VECTOR2I( KiROUND( want.x ), KiROUND( want.y ) );
        return true;
    }

    /// The agent's hard rules for part i at aPos / aRot: board edge, region.
    bool ruled( int i, const VECTOR2I& aPos, int aRot ) const
    {
        const PART& p = m_parts[i];

        if( p.edgeSide < 0 && !p.hasRegion )
            return true;

        BOX2I b = boxAt( i, aPos, aRot );

        if( p.hasRegion && !( p.region.Contains( b.GetOrigin() ) && p.region.Contains( b.GetEnd() ) ) )
            return false;

        if( const int side = overSide( i, aRot ); side >= 0 && p.edgeSide >= 0 )
        {
            // its opening on the edge asked for, its edge line on the board's edge
            if( p.edgeSide != EDGE_ANY && side != p.edgeSide )
                return false;

            return std::abs( edgeLineAt( i, aPos, side ) - boardEdge( side ) ) <= 1000;
        }

        if( p.edgeSide >= 0 )
        {
            const int tol = m_opt.edge + 2 * m_opt.grid;
            const int d[4] = { b.GetLeft() - m_area.GetLeft(), m_area.GetRight() - b.GetRight(),
                               b.GetTop() - m_area.GetTop(), m_area.GetBottom() - b.GetBottom() };

            // along: its long side parallel to the edge it is at (left / right: taller than wide)
            auto alongOk = [&]( int aSide )
            {
                if( !p.along || b.GetWidth() == b.GetHeight() )
                    return true;

                return ( aSide == EDGE_LEFT || aSide == EDGE_RIGHT ) == ( b.GetHeight() > b.GetWidth() );
            };

            if( p.edgeSide == EDGE_ANY )
            {
                for( int s = 0; s < 4; ++s )
                    if( d[s] <= tol && alongOk( s ) )
                        return true;

                return false;
            }

            return d[p.edgeSide] <= tol && alongOk( p.edgeSide );
        }

        return true;
    }

    /// Where the rules want part i near aTarget: onto its edge (the nearest one for "any"),
    /// into its region.
    VECTOR2I ruleTarget( int i, const VECTOR2I& aTarget, int aRot ) const
    {
        const PART& p = m_parts[i];
        VECTOR2I    t = aTarget;
        const BOX2I rel = m_work[i].box[at( p, aRot )];

        if( const int side = overSide( i, aRot ); side >= 0 && p.edgeSide >= 0 )
        {
            // the anchor that puts its edge line on the board's edge
            const int want = boardEdge( side );

            switch( side )
            {
            case EDGE_LEFT:   t.x = want + p.edgeLine; break;
            case EDGE_RIGHT:  t.x = want - p.edgeLine; break;
            case EDGE_TOP:    t.y = want + p.edgeLine; break;
            default:          t.y = want - p.edgeLine; break;
            }
        }
        else if( p.edgeSide >= 0 )
        {
            const int x[2] = { m_area.GetLeft() + m_opt.edge - rel.GetLeft(), m_area.GetRight() - m_opt.edge - rel.GetRight() };
            const int y[2] = { m_area.GetTop() + m_opt.edge - rel.GetTop(), m_area.GetBottom() - m_opt.edge - rel.GetBottom() };
            int       side = p.edgeSide;

            if( side == EDGE_ANY )
            {
                const int d[4] = { std::abs( t.x - x[0] ), std::abs( t.x - x[1] ), std::abs( t.y - y[0] ),
                                   std::abs( t.y - y[1] ) };
                side = (int) ( std::min_element( d, d + 4 ) - d );
            }

            if( side == EDGE_LEFT || side == EDGE_RIGHT )
                t.x = x[side == EDGE_RIGHT];
            else
                t.y = y[side == EDGE_BOTTOM];
        }

        if( p.hasRegion )
        {
            t.x = std::clamp( t.x, p.region.GetLeft() - rel.GetLeft(),
                              std::max( p.region.GetLeft() - rel.GetLeft(), p.region.GetRight() - rel.GetRight() ) );
            t.y = std::clamp( t.y, p.region.GetTop() - rel.GetTop(),
                              std::max( p.region.GetTop() - rel.GetTop(), p.region.GetBottom() - rel.GetBottom() ) );
        }

        return t;
    }

    bool legalAt( int i, const VECTOR2I& aPos, int aRot ) const
    {
        if( m_met )
            return legalCounted( i, aPos, aRot );

        if( !ruled( i, aPos, aRot ) )
            return false;

        return free( i, aPos, aRot ) && insideFor( i, aPos, aRot );
    }

    /// legalAt's answer, and what was in the way counted in m_met
    bool legalCounted( int i, const VECTOR2I& aPos, int aRot ) const
    {
        m_met->tried = true;

        if( !ruled( i, aPos, aRot ) )
            return false;

        m_met->ruled = true;

        if( !free( i, aPos, aRot ) )
        {
            if( m_lastMet >= 0 )
                m_met->parts[m_lastMet]++;
            else
                m_met->kinds[-1 - m_lastMet]++;

            return false;
        }

        if( insideFor( i, aPos, aRot ) )
            return true;

        m_met->edge++;
        return false;
    }

    /// Nearest legal anchor to aTarget for part i in rotation aRot (square rings on the grid).
    bool nearestLegal( int i, const VECTOR2I& aTarget, int aRot, VECTOR2I& aOut, int aMaxRing = -1 ) const
    {
        const int g = m_opt.grid;
        VECTOR2I  t( KiROUND( (double) aTarget.x / g ) * g, KiROUND( (double) aTarget.y / g ) * g );

        // keep the search inside what could fit at all
        const BOX2I& rel = m_work[i].box[at( m_parts[i], aRot )];
        int          xmin = m_area.GetLeft() - rel.GetLeft(), xmax = m_area.GetRight() - rel.GetRight();
        int          ymin = m_area.GetTop() - rel.GetTop(), ymax = m_area.GetBottom() - rel.GetBottom();

        // a connector over the edge: its edge line on the edge exactly (off the grid), along it
        // on the grid
        if( const int side = overSide( i, aRot ); side >= 0 && m_parts[i].edgeSide >= 0 )
        {
            const VECTOR2I on = ruleTarget( i, aTarget, aRot );

            if( side == EDGE_LEFT || side == EDGE_RIGHT )
                xmin = xmax = t.x = on.x;
            else
                ymin = ymax = t.y = on.y;
        }

        if( xmin > xmax || ymin > ymax )
            return false;

        t.x = std::clamp( t.x, xmin, xmax );
        t.y = std::clamp( t.y, ymin, ymax );

        int maxRing = (int) ( std::max( m_area.GetWidth(), m_area.GetHeight() ) / g ) + 2;

        if( aMaxRing >= 0 )
            maxRing = std::min( maxRing, aMaxRing );

        for( int r = 0; r <= maxRing; ++r )
        {
            if( expired() )
            {
                if( m_met )
                    m_met->expired = true;

                return false;
            }

            double   best = std::numeric_limits<double>::max();
            bool     found = false;
            VECTOR2I bestPos;

            auto tryAt = [&]( int dx, int dy )
            {
                VECTOR2I c( t.x + dx * g, t.y + dy * g );

                if( c.x < xmin || c.x > xmax || c.y < ymin || c.y > ymax )
                    return;

                double d = ( VECTOR2D( c ) - VECTOR2D( aTarget ) ).EuclideanNorm();

                if( d >= best )
                    return;

                if( legalAt( i, c, aRot ) )
                {
                    best = d;
                    bestPos = c;
                    found = true;
                }
            };

            if( r == 0 )
            {
                tryAt( 0, 0 );
            }
            else
            {
                for( int k = -r; k <= r; ++k )
                {
                    tryAt( k, -r );
                    tryAt( k, r );

                    if( k != -r && k != r )
                    {
                        tryAt( -r, k );
                        tryAt( r, k );
                    }
                }
            }

            if( found )
            {
                aOut = bestPos;
                return true;
            }
        }

        return false;
    }

    void global()
    {
        // Start: movable parts off the board at its centre on a small golden-angle spiral
        // (distinct, deterministic).
        const VECTOR2I c = m_area.Centre();
        const double   spread = 0.15 * std::min( m_area.GetWidth(), m_area.GetHeight() );
        int            k = 0;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            PART& p = m_parts[i];

            if( !p.movable )
                continue;

            if( m_newcomer[i] )
            {
                double a = k * 2.39996 + m_variant * 1.1;
                double rr = spread * std::sqrt( ( k + 0.5 ) / ( m_parts.size() + 1.0 ) );

                p.pos = c + VECTOR2I( KiROUND( rr * std::cos( a ) ), KiROUND( rr * std::sin( a ) ) );
            }

            k++;
        }

        // Attraction, with every part counted as placed for the pull
        std::vector<bool> wasPlaced( m_parts.size() );

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            wasPlaced[i] = m_work[i].placed;
            m_work[i].placed = true;
        }

        // Parts already on the board keep their place as the target (auto_place on a laid-out
        // board improves it rather than starting over); newcomers are pulled in.
        for( int it = 0; it < 60; ++it )
        {
            refreshBlocks();

            for( size_t i = 0; i < m_parts.size(); ++i )
            {
                if( !m_parts[i].movable || !m_newcomer[i] )
                    continue;

                VECTOR2I want;

                if( pullPoint( (int) i, m_parts[i].rot, want ) )
                    m_parts[i].pos = ( m_parts[i].pos + want ) / 2;
            }
        }

        for( size_t i = 0; i < m_parts.size(); ++i )
            m_work[i].placed = wasPlaced[i];
    }

    /// With nothing fixed pulling on them, the placed group's wire length is the same anywhere:
    /// move it to the middle of the board (when it stays legal there).
    void centre()
    {
        BOX2I group;
        bool  any = false;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( !m_parts[i].movable || !m_work[i].placed )
                continue;

            for( const PAD& pad : m_parts[i].pads )
            {
                if( pad.net < 0 )
                    continue;

                for( auto [q, b] : m_netPads[pad.net] )
                {
                    if( !m_parts[q].movable )
                        return;     // tied to something fixed: stay where the pull put it
                }
            }

            BOX2I box = boxAt( (int) i, m_parts[i].pos, m_parts[i].rot );

            if( any )
                group.Merge( box );
            else
                group = box;

            any = true;
        }

        if( !any )
            return;

        const int g = m_opt.grid;
        VECTOR2I  d = m_area.Centre() - group.Centre();
        d = VECTOR2I( KiROUND( (double) d.x / g ) * g, KiROUND( (double) d.y / g ) * g );

        if( d == VECTOR2I( 0, 0 ) )
            return;

        std::vector<VECTOR2I> keep;

        for( PART& p : m_parts )
        {
            keep.push_back( p.pos );

            if( p.movable )
                p.pos += d;
        }

        bucketRebuild();

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( !m_parts[i].movable || !m_work[i].placed )
                continue;

            if( !legalAt( (int) i, m_parts[i].pos, m_parts[i].rot ) )
            {
                for( size_t j = 0; j < m_parts.size(); ++j )
                    m_parts[j].pos = keep[j];

                bucketRebuild();
                return;
            }
        }
    }

    /// What part i mostly met while a spot was looked for (m_met): "U7: mostly blocked by U1, J1
    /// (fixed)". Only what the search ran into first at each spot: no shares, no advice. "" when it
    /// met nothing (bigger than the board: said elsewhere).
    std::string whyBlocked( int i, const RESULT& aRes ) const
    {
        const PART& p = m_parts[i];

        if( m_met->expired )
            return p.ref + ": the time ran out before a spot was found (time_limit)";

        if( !m_met->ruled )
        {
            std::string rules = p.edgeSide >= 0 ? "edge" : "";

            if( p.hasRegion )
                rules += rules.empty() ? "region" : " and region";

            // (nowhere tried at all: it is bigger than the board)
            return !m_met->tried || rules.empty() ? std::string() : p.ref + ": no spot meets its own " + rules + " rule";
        }

        std::vector<std::pair<int, std::string>> by;
        int                                      all = 0;

        for( size_t j = 0; j < m_met->parts.size(); ++j )
        {
            const int n = m_met->parts[j];

            if( n == 0 )
                continue;

            const std::string& ref = m_parts[j].ref;
            const bool left = std::find( aRes.unplaced.begin(), aRes.unplaced.end(), ref ) != aRes.unplaced.end();
            by.emplace_back( n, ref + ( left ? " (not placed either)" : m_parts[j].movable ? "" : " (fixed)" ) );
        }

        static const char* KINDS[MET::KIND_COUNT] = { "a keep-out area", "tracks / vias", "copper text or graphics" };

        for( int k = 0; k < MET::KIND_COUNT; ++k )
            by.emplace_back( m_met->kinds[k], KINDS[k] );

        by.emplace_back( m_met->edge, "the board's edge" );

        for( const auto& [n, what] : by )
            all += n;

        std::sort( by.begin(), by.end(), []( const auto& a, const auto& b )
                   { return a.first != b.first ? a.first > b.first : a.second < b.second; } );

        std::string list;

        for( size_t k = 0; k < by.size() && k < 3; ++k )
        {
            if( by[k].first == 0 || by[k].first * 10 < all )     // (met now and then: not what blocks it)
                break;

            list += ( k ? ", " : "" ) + by[k].second;
        }

        return list.empty() ? std::string() : p.ref + ": mostly blocked by " + list;
    }

    void legalize( RESULT& aRes )
    {
        bucketRebuild();
        std::vector<int> order;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_parts[i].movable )
                order.push_back( (int) i );
        }

        // big parts first (odd variants: the most connected first), satellites after
        std::stable_sort( order.begin(), order.end(),
                          [&]( int a, int b )
                          {
                              double aa = (double) m_work[a].box[0].GetArea(), ab = (double) m_work[b].box[0].GetArea();
                              size_t pa = m_parts[a].pads.size(), pb = m_parts[b].pads.size();

                              if( m_variant & 1 )
                                  return pa != pb ? pa > pb : aa > ab;

                              return aa != ab ? aa > ab : pa > pb;
                          } );

        // Parts on no net (mounting holes, logos, fiducials) have nothing to pull them anywhere:
        // they go last, to the board's corners, then the middles of its edges.
        auto connected = [&]( int i )
        {
            return std::any_of( m_parts[i].pads.begin(), m_parts[i].pads.end(),
                                []( const PAD& p ) { return p.net >= 0; } );
        };

        std::stable_partition( order.begin(), order.end(), connected );

        // parts with a place given by the rules (connectors on an edge, parts in a region) first:
        // they frame the rest
        std::stable_partition( order.begin(), order.end(),
                               [&]( int i ) { return m_parts[i].edgeSide >= 0 || m_parts[i].hasRegion; } );

        // decoupling caps right after their IC, before anything else takes the room at its pins;
        // the caps of an IC that is there already after the ruled parts. Half the starts leave
        // them for last, as the other small parts: on a full board the big ones need the room
        // first, and a start that places more parts wins.
        if( !( m_variant & 2 ) )
        {
            std::vector<int> rest, caps, done;

            for( int i : order )
                ( m_work[i].decap && m_parts[i].edgeSide < 0 && !m_parts[i].hasRegion ? caps : rest ).push_back( i );

            // (small ones first: nearest to the pin)
            std::stable_sort( caps.begin(), caps.end(),
                              [&]( int a, int b ) { return m_work[a].box[0].GetArea() < m_work[b].box[0].GetArea(); } );

            auto capsOf = [&]( auto aTake )
            {
                for( int c : caps )
                {
                    if( aTake( m_work[c].affPart ) && std::find( done.begin(), done.end(), c ) == done.end() )
                        done.push_back( c );
                }
            };

            bool ruledPart = true;

            for( int i : rest )
            {
                const bool isRuled = m_parts[i].edgeSide >= 0 || m_parts[i].hasRegion;

                if( ruledPart && !isRuled )
                {
                    // the ruled parts are all in: their caps, and those of the parts already placed
                    capsOf( [&]( int ic ) { return m_work[ic].placed || std::find( done.begin(), done.end(), ic ) != done.end(); } );
                    ruledPart = false;
                }

                done.push_back( i );

                if( !isRuled )
                    capsOf( [&]( int ic ) { return ic == i; } );
            }

            capsOf( []( int ) { return true; } );
            order = std::move( done );
        }

        const VECTOR2I spots[8] = { m_area.GetOrigin(),
                                    { m_area.GetRight(), m_area.GetTop() },
                                    m_area.GetEnd(),
                                    { m_area.GetLeft(), m_area.GetBottom() },
                                    { m_area.Centre().x, m_area.GetTop() },
                                    { m_area.GetRight(), m_area.Centre().y },
                                    { m_area.Centre().x, m_area.GetBottom() },
                                    { m_area.GetLeft(), m_area.Centre().y } };
        int spot = 0;
        int placedCount = 0;

        for( int i : order )
        {
            refreshBlocks();     // the block's parts placed so far
            VECTOR2I target = m_parts[i].pos, at;

            if( !connected( i ) && m_newcomer[i] )
                target = spots[spot++ % 8];

            // On each side it may use: satellites go to what they belong to, now that it has its
            // final place (on the back right under the pin: the part above doesn't block it);
            // in its rotation or, when that doesn't fit, the other three. The back has to win by
            // backPenalty.
            const bool startSide = m_parts[i].back;
            const int  startRot = m_parts[i].rot;
            const VECTOR2I start = target;
            MET        metHere;
            metHere.parts.assign( m_parts.size(), 0 );
            m_met = &metHere;
            bool       ok = false;
            double     bestD = 0;
            VECTOR2I   bestAt;
            int        bestRot = startRot;
            bool       bestSide = startSide;

            for( int s = 0; s < ( m_parts[i].canFlip ? 2 : 1 ); ++s )
            {
                m_parts[i].back = s == 0 ? startSide : !startSide;
                VECTOR2I tgt = start;

                if( m_work[i].affPart >= 0 && m_work[m_work[i].affPart].placed )
                    pullPoint( i, startRot, tgt );

                // a near rule with partners placed: right next to them
                nearTarget( i, startRot, tgt );

                bool     found = false;
                VECTOR2I spot;
                int      rot = startRot;

                // a decoupling cap: the rotation that brings its pad nearest to the pin
                if( m_work[i].decap && m_work[m_work[i].affPart].placed )
                {
                    const VECTOR2I keepPos = m_parts[i].pos;
                    const int      keepRot = m_parts[i].rot;
                    double         least = std::numeric_limits<double>::max();

                    for( int k = 0; k < 4; ++k )
                    {
                        const int r = ( startRot + k ) & 3;
                        VECTOR2I  want, here;

                        if( ( k && !m_opt.rotate ) || ( m_parts[i].fixedRot >= 0 && r != ( m_parts[i].fixedRot & 3 ) ) )
                            continue;

                        // at its pin; with a near rule also where that one wants it
                        std::vector<VECTOR2I> aims;

                        if( pullPoint( i, r, want ) )
                            aims.push_back( want );

                        if( nearTarget( i, r, want ) )
                            aims.push_back( want );

                        for( const VECTOR2I& aim : aims )
                        {
                            if( !nearestLegal( i, ruleTarget( i, aim, r ), r, here ) )
                                continue;

                            m_parts[i].pos = here;
                            m_parts[i].rot = r;
                            const double d = ( VECTOR2D( padPos( i, m_work[i].affPad ) )
                                               - VECTOR2D( padPos( m_work[i].affPart, m_work[i].affOther ) ) ).EuclideanNorm()
                                             + 10.0 * nearExcess( i );
                            m_parts[i].pos = keepPos;
                            m_parts[i].rot = keepRot;

                            if( d < least )
                            {
                                least = d;
                                spot = here;
                                rot = r;
                                found = true;
                            }
                        }
                    }
                }
                else if( nearestLegal( i, ruleTarget( i, tgt, startRot ), startRot, spot ) )
                    found = true;

                for( int k = 1; k < 4 && !found && m_opt.rotate && m_parts[i].fixedRot < 0; ++k )
                {
                    rot = ( startRot + k ) & 3;
                    found = nearestLegal( i, ruleTarget( i, tgt, rot ), rot, spot );
                }

                if( !found )
                    continue;

                double d = ( VECTOR2D( spot ) - VECTOR2D( tgt ) ).EuclideanNorm()
                           + ( m_parts[i].back ? m_opt.backPenalty : 0 );

                // a satellite: how close its pad gets to the pin is what counts
                if( m_work[i].affPart >= 0 && m_work[m_work[i].affPart].placed )
                {
                    VECTOR2I keepPos = m_parts[i].pos;
                    int      keepRot = m_parts[i].rot;
                    m_parts[i].pos = spot;
                    m_parts[i].rot = rot;
                    d = ( VECTOR2D( padPos( i, m_work[i].affPad ) )
                          - VECTOR2D( padPos( m_work[i].affPart, m_work[i].affOther ) ) ).EuclideanNorm()
                        + ( m_parts[i].back ? m_opt.backPenalty : 0 );
                    m_parts[i].pos = keepPos;
                    m_parts[i].rot = keepRot;
                }

                if( !ok || d < bestD )
                {
                    ok = true;
                    bestD = d;
                    bestAt = spot;
                    bestRot = rot;
                    bestSide = m_parts[i].back;
                }
            }

            m_parts[i].back = bestSide;
            m_parts[i].rot = bestRot;
            at = bestAt;

            if( !ok )
            {
                if( std::string why = whyBlocked( i, aRes ); !why.empty() )
                    aRes.blocked.push_back( why );
            }

            m_met = nullptr;

            if( cancelled() )
                return;

            if( ok )
            {
                m_parts[i].pos = at;
                m_work[i].placed = true;
                bucketUpdate( i );
            }
            else
            {
                aRes.unplaced.push_back( m_parts[i].ref );

                // It stays where it is (it isn't moved): when that is on the board (even partly:
                // a connector over the edge), the parts placed after it must keep clear of it,
                // as of a fixed part.
                m_parts[i].pos = m_startPos[i];
                m_parts[i].rot = m_startRot[i];
                m_parts[i].back = m_work[i].startBack;

                if( m_area.Intersects( boxAt( i, m_parts[i].pos, m_parts[i].rot ) ) )
                {
                    m_parts[i].movable = false;
                    m_work[i].placed = true;
                    bucketUpdate( i );
                }
            }

            if( m_opt.progress )
                raise( m_opt.progress->placed, ++placedCount );
        }
    }

    bool refine()
    {
        refreshBlocks();
        refreshEdges();
        bool             improved = false;
        std::vector<int> order;

        for( size_t i = 0; i < m_parts.size(); ++i )
        {
            if( m_parts[i].movable && m_work[i].placed )
                order.push_back( (int) i );
        }

        std::stable_sort( order.begin(), order.end(),
                          [&]( int a, int b ) { return m_parts[a].pads.size() > m_parts[b].pads.size(); } );

        for( int i : order )
        {
            if( expired() )
                return improved;

            PART&    p = m_parts[i];
            VECTOR2I keepPos = p.pos;
            int      keepRot = p.rot;
            bool     keepBack = p.back;
            double   bestCost = localCost( i ) + crossCost( i ) + ( p.back && p.canFlip ? m_opt.backPenalty : 0 );
            VECTOR2I bestPos = keepPos;
            int      bestRot = keepRot;
            bool     bestBack = keepBack;

            for( int t = 0; t < ( m_opt.rotate ? 4 : 1 ) * ( p.canFlip ? 2 : 1 ); ++t )
            {
                const int r = m_opt.rotate ? t % 4 : 0;
                int       rot = m_opt.rotate ? r : keepRot;

                if( p.fixedRot >= 0 && rot != ( p.fixedRot & 3 ) )
                    continue;
                p.back = ( t / ( m_opt.rotate ? 4 : 1 ) ) == 0 ? keepBack : !keepBack;
                VECTOR2I want, at;

                if( !pullPoint( i, rot, want ) )
                    continue;

                // where the wires pull it, and (near rules) next to its partners
                std::vector<VECTOR2I> cands = { ruleTarget( i, want, rot ) };
                VECTOR2I              nt;

                if( nearTarget( i, rot, nt ) )
                    cands.push_back( ruleTarget( i, nt, rot ) );

                // turned where it is: may cross less without being nearer to anything
                if( m_opt.crossWeight > 0 && !m_work[i].decap && ( rot != keepRot || p.back != keepBack ) )
                    cands.push_back( ruleTarget( i, keepPos, rot ) );

                for( const VECTOR2I& cand : cands )
                {
                    // a spot farther from where the wires pull than the part is now rarely
                    // helps: don't search the whole board for one (near targets: a bit more)
                    int maxRing = (int) ( ( VECTOR2D( keepPos ) - VECTOR2D( cand ) ).EuclideanNorm() / m_opt.grid ) + 3;

                    if( &cand != &cands[0] )
                        maxRing += (int) ( 10000000 / m_opt.grid );

                    if( !nearestLegal( i, cand, rot, at, maxRing ) )
                        continue;

                    p.pos = at;
                    p.rot = rot;
                    double cost = localCost( i ) + ( p.back && p.canFlip ? m_opt.backPenalty : 0 );

                    // (the crossings only where the wires alone do not lose already)
                    if( cost < bestCost - 1000.0 )
                        cost += crossCost( i );

                    if( cost < bestCost - 1000.0 )      // at least 1 µm better
                    {
                        bestCost = cost;
                        bestPos = at;
                        bestRot = rot;
                        bestBack = p.back;
                    }
                }
            }

            p.pos = bestPos;
            p.rot = bestRot;
            p.back = bestBack;

            if( bestPos != keepPos || bestRot != keepRot || bestBack != keepBack )
            {
                improved = true;
                bucketUpdate( i );
                refreshEdges( i );
            }
        }

        // Swap parts of about the same size (two resistors, two caps): kept when the wire
        // length of both goes down and both still fit.
        for( size_t a = 0; a < order.size() && !expired(); ++a )
        {
            for( size_t bi = a + 1; bi < order.size(); ++bi )
            {
                int   i = order[a], j = order[bi];
                PART &p = m_parts[i], &q = m_parts[j];
                if( p.back != q.back )
                    continue;

                BOX2I bp = m_work[i].box[at( p, p.rot )], bq = m_work[j].box[at( q, q.rot )];

                if( std::abs( bp.GetWidth() - bq.GetWidth() ) > m_opt.grid
                    || std::abs( bp.GetHeight() - bq.GetHeight() ) > m_opt.grid )
                    continue;

                double before = localCost( i ) + localCost( j );
                std::swap( p.pos, q.pos );

                bool better = legalAt( i, p.pos, p.rot ) && legalAt( j, q.pos, q.rot );

                if( better )
                {
                    double after = localCost( i ) + localCost( j );

                    // the crossings (slower) only where they can decide
                    if( m_opt.crossWeight > 0 )
                    {
                        std::swap( p.pos, q.pos );
                        before += crossCost( i, j );
                        std::swap( p.pos, q.pos );

                        if( after < before - 1000.0 )
                            after += crossCost( i, j );
                    }

                    better = after < before - 1000.0;
                }

                if( better )
                {
                    improved = true;
                    bucketUpdate( i );
                    bucketUpdate( j );
                    refreshEdges( i );
                    refreshEdges( j );
                }
                else
                {
                    std::swap( p.pos, q.pos );
                }
            }
        }

        return improved;
    }

    std::vector<PART>&                            m_parts;
    int                                           m_netCount;
    const SHAPE_POLY_SET&                         m_outline;
    OPTIONS                                       m_opt;
    BOX2I                                         m_area;
    std::vector<WORK>                             m_work;
    std::vector<std::vector<std::pair<int, int>>> m_netPads;
    std::vector<double>                           m_weight;
    std::vector<std::vector<EDGE>>                m_edges;      ///< per net, its straight connections (crossWeight)
    std::vector<FLAT_EDGE>                        m_flat;       ///< the same, all nets
    mutable std::vector<EDGE>                     m_tree;       ///< crossCost()'s own, kept for speed
    mutable std::vector<std::pair<int, EDGE>>     m_mine;
    mutable std::vector<unsigned>                 m_own;
    mutable unsigned                              m_ownNow = 0;
    std::vector<bool>                             m_newcomer;
    std::vector<VECTOR2I>                         m_startPos;   ///< where the parts were
    std::vector<int>                              m_startRot;
    int                                           m_variant = 0;
    std::vector<std::vector<int>>                 m_satellites;
    std::vector<std::vector<int>>                 m_buckets;
    std::vector<BOX2I>                            m_bucketAt;
    VECTOR2I                                      m_bucketOrigin;
    int                                           m_bucketW = 1, m_bucketH = 1;
    mutable std::vector<unsigned>                 m_stamp;
    /// What the spots tried for one part ran into, while the first placement looks for one (null
    /// otherwise: improving does not count)
    struct MET
    {
        enum KIND { KEEPOUT, TRACK, DRAWING, KIND_COUNT };

        std::vector<int>   parts;                  ///< by part: spots
        int                kinds[KIND_COUNT] = {};
        int                edge = 0;               ///< past the outline
        bool               tried = false;
        bool               ruled = false;          ///< a spot within its own rules was tried
        bool               expired = false;
    };

    // what the last free() ran into: a part, or -1 - MET::KIND (legalAt counts it)
    void met( int j ) const { m_lastMet = j; }
    void metKind( MET::KIND aKind ) const { m_lastMet = -1 - aKind; }

    mutable int                                   m_lastMet = 0;

    MET*                                          m_met = nullptr;
    mutable unsigned                              m_stampNow = 0;
    int                                           m_maxHoleGap = 0;
    int                                           m_maxEscape = 0;
    mutable int                                   m_blockers[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };   ///< free()
    mutable unsigned                              m_nextBlocker = 0;
    int                                           m_onlyPart = -1;     ///< free(): only this part is there (whyFar)
    std::vector<std::vector<int>>                 m_members;    ///< per block
    std::vector<std::vector<int>>                 m_nearOf;     ///< near rules a part is in
    bool                                          m_soft = false;
    std::vector<VECTOR2D>                         m_blockSum;
    std::vector<int>                              m_blockN;
    std::vector<VECTOR2D>                         m_cachedCentre;
    double                                        m_softWeight = m_opt.groupWeight;

    std::chrono::steady_clock::time_point         m_deadline;
    bool                                          m_hasDeadline = false;
    bool                                          m_limited = false;   ///< improving: the deadline applies
    mutable bool                                  m_late = false;
    std::function<bool( uint64_t )>               m_claim;
    bool                                          m_duplicate = false;
};

} // namespace


int MouthAt( int aMouth, int aRot )
{
    if( aMouth < 0 || aMouth >= EDGE_ANY )
        return -1;

    const VECTOR2I d = rotated( SIDE_DIR[aMouth], aRot );

    for( int s = 0; s < 4; ++s )
    {
        if( ( d - SIDE_DIR[s] ).EuclideanNorm() < 10 )
            return s;
    }

    return -1;
}


RESULT Place( std::vector<PART>& aParts, int aNetCount, const SHAPE_POLY_SET& aOutline, const OPTIONS& aOptions )
{
    // A placement depends on where it starts: a few starts (spiral phase, order), keep the one
    // that places the most parts with the shortest wire length.
    // The starts are independent (own copy of the parts, the outline only read): run them in
    // parallel.
    const int                      starts = aOptions.measureOnly ? 1 : std::max( 1, aOptions.starts );
    std::vector<std::vector<PART>> parts( starts, aParts );
    std::vector<RESULT>            results( starts );
    std::vector<char>              duplicate( starts, 0 );
    std::vector<std::thread>       threads;

    // one time limit for all starts (they run side by side)
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds( (int64_t) ( aOptions.timeLimit * 1000 ) );
    std::mutex         seenMutex;
    std::set<uint64_t> seen;

    auto claim = [&]( uint64_t aLayout )
    {
        std::lock_guard<std::mutex> lock( seenMutex );
        return seen.insert( aLayout ).second;
    };

    for( int v = 0; v < starts; ++v )
    {
        threads.emplace_back(
                [&, v]()
                {
                    PLACER placer( parts[v], aNetCount, aOutline, aOptions, v + aOptions.seed * starts );
                    placer.Limit( deadline, aOptions.timeLimit > 0, claim );
                    results[v] = placer.Run();
                    duplicate[v] = placer.Duplicate();
                } );
    }

    for( std::thread& t : threads )
        t.join();

    int best = 0;

    while( best + 1 < starts && duplicate[best] )
        best++;

    for( int v = best + 1; v < starts; ++v )
    {
        if( duplicate[v] )
            continue;

        const RESULT &a = results[v], &b = results[best];

        // the most parts placed, then the most of the agent's near rules met, then the score
        if( std::make_tuple( a.unplaced.size(), a.violations.size(), a.score )
            < std::make_tuple( b.unplaced.size(), b.violations.size(), b.score ) )
            best = v;
    }

    if( aOptions.progress && aOptions.progress->cancel )
    {
        RESULT res;
        res.cancelled = true;
        return res;      // aParts as they were
    }

    // The parts were all placed already: the new placement has to be better than that. Not when
    // decoupling caps may go under their pins now and some did: that is what was asked for.
    const RESULT& r = results[best];

    if( aOptions.keepBetterStart && r.startUsable && !( aOptions.backSatellites && r.flipped > 0 )
        && ( !r.unplaced.empty() || r.score >= r.scoreBefore ) )
    {
        RESULT kept = r;
        kept.keptStart = true;
        return kept;     // aParts as they were
    }

    aParts = std::move( parts[best] );
    return results[best];
}


double Hpwl( const std::vector<PART>& aParts, int aNetCount )
{
    PLACER placer( const_cast<std::vector<PART>&>( aParts ), aNetCount, SHAPE_POLY_SET(), OPTIONS() );
    return placer.hpwl();
}

} // namespace kicadd::autoplace
