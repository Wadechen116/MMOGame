#pragma once

#include <SkillEffects.h>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <algorithm>
#include <cmath>

namespace mmo::qtclient {

enum class SkillEffectLayer { Ground, AboveActors };

// Stateless presentation: the caller owns accepted events, their facing snapshot,
// the clock and the same world projection used by actors. No combat authority.
class SkillEffectPainter {
    static constexpr qreal Pi = 3.14159265358979323846;
    static bool finite(QPointF p)
    {
        return std::isfinite(p.x()) && std::isfinite(p.y()) &&
            std::abs(p.x()) <= 10000000 && std::abs(p.y()) <= 10000000;
    }
public:
    static constexpr int MaxParticlesPerFrame = 1024;
    template<class Project>
    static void Draw(QPainter& painter,const mmo::client::SkillEffectQueue& queue,
                     uint64_t nowMs,SkillEffectLayer layer,const Project& project,qreal pixelsPerTile)
    {
        const auto active = std::min(queue.Events().size(),mmo::client::SkillEffectQueue::MaxEntries);
        const int share = active ? std::min(128,MaxParticlesPerFrame/int(active)) : 128;
        std::size_t count = 0;
        for (const auto& event : queue.Events()) {
            if (count++ >= mmo::client::SkillEffectQueue::MaxEntries) break;
            DrawEvent(painter,event,nowMs,layer,project,pixelsPerTile,share);
        }
    }

    // Public for deterministic QImage tests without a GameSession or widget.
    template<class Project>
    static void DrawEvent(QPainter& p,const mmo::client::SkillEffectEvent& e,
                          uint64_t nowMs,SkillEffectLayer layer,const Project& project,qreal pixelsPerTile,
                          int particleBudget = 128)
    {
        using namespace mmo::client;
        if (e.characterClass < 0 || e.characterClass > 3 || e.slot < 0 || e.slot > 3 ||
            !e.actorId || nowMs < e.startedMs || !std::isfinite(pixelsPerTile) || pixelsPerTile <= 0 ||
            !std::isfinite(e.facingRadians) ||
            (e.phase != SkillEffectPhase::Cast && e.phase != SkillEffectPhase::Impact)) return;
        const bool cast = e.phase == SkillEffectPhase::Cast;
        if (e.genericImpact ? (cast || e.skillId != 0 || e.slot != 0) :
            e.skillId != uint32_t(e.characterClass*4+e.slot+1)) return;
        const auto style = DescribeSkillEffect(e.characterClass,e.slot,e.level);
        if (!style.lifetimeMs || nowMs-e.startedMs >= style.lifetimeMs) return;
        const QPointF origin(e.originX,e.originY),target(e.targetX,e.targetY);
        if (!finite(origin) || !finite(target) || std::abs(origin.x()) > 1000000 ||
            std::abs(origin.y()) > 1000000 || std::abs(target.x()) > 1000000 || std::abs(target.y()) > 1000000) return;
        const qreal t = qreal(nowMs-e.startedMs)/qreal(style.lifetimeMs);
        const qreal brightness = std::clamp(qreal(style.brightness),qreal(0.3),qreal(1));
        const qreal fade = std::min(qreal(1),t*9+0.18)*(1-t)*(cast ? 0.52 : 0.90)*(0.7+0.3*brightness);
        const qreal scale = std::clamp(pixelsPerTile,qreal(8),qreal(96));
        const qreal radius = std::clamp(qreal(style.radiusTiles),qreal(0.35),qreal(3.5));
        const int layers = std::clamp(int(style.layers),1,5);
        const int particles = std::min(std::clamp(int(style.particles),3,128),std::clamp(particleBudget,1,128));
        const QPointF centre = cast ? origin : target;
        const qreal heading = NormalizeSkillFacing(e.facingRadians);
        const QPointF forwardAxis(std::cos(heading),std::sin(heading));
        const QPointF sideAxis(-forwardAxis.y(),forwardAxis.x());
        // Horizontal offsets live in the actor's world-space forward/side frame.
        // Project AFTER rotating that frame, so camera yaw/tilt foreshorten every
        // blade, trail and footprint. Height stays screen-up: a north-facing ice
        // column is still upright rather than a rotated screen-space sprite.
        const auto at = [&](qreal forward,qreal side,qreal height=0) {
            const auto ground = project(centre+forwardAxis*forward+sideAxis*side);
            return ground+QPointF(0,-height*scale);
        };
        if (!finite(at(0,0)) || !finite(project(origin))) return;
        QColor primary = QColor::fromRgb(style.primaryRgb);
        QColor secondary = QColor::fromRgb(style.secondaryRgb);
        p.save();
        p.setOpacity(p.opacity()*std::clamp(fade,qreal(0),qreal(0.9)));
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(primary,1.5,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
        const auto stroke = [&](QPointF a,QPointF b,QColor color,qreal width) {
            if (!finite(a) || !finite(b)) return;
            p.setPen(QPen(color,width,Qt::SolidLine,Qt::RoundCap)); p.drawLine(a,b);
        };
        const auto polygon = [&](const QPolygonF& points,QColor color,qreal width,QColor fill=Qt::transparent) {
            if (points.isEmpty() || std::any_of(points.cbegin(),points.cend(),[](QPointF point) { return !finite(point); })) return;
            p.setPen(QPen(color,width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
            p.setBrush(fill); p.drawPolygon(points); p.setBrush(Qt::NoBrush);
        };
        const auto arc = [&](qreal forward,qreal side,qreal height,qreal forwardRadius,qreal sideRadius,
                             qreal first,qreal span,QColor color,qreal width) {
            QPainterPath path;
            for (int i=0;i<=48;++i) {
                const qreal angle = first+span*qreal(i)/48;
                const auto point = at(forward+std::cos(angle)*forwardRadius,
                                      side+std::sin(angle)*sideRadius,height);
                if (!finite(point)) return;
                if (!i) path.moveTo(point); else path.lineTo(point);
            }
            p.setPen(QPen(color,width,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin)); p.drawPath(path);
        };
        const auto arrow = [&](QPointF tail,QPointF head,QColor color,qreal width=2) {
            if (!finite(tail) || !finite(head)) return;
            stroke(tail,head,color,width);
            const auto v = head-tail; const qreal length = std::hypot(v.x(),v.y());
            if (length <= 0.01) return;
            const auto unit = v/length; const QPointF side(-unit.y(),unit.x());
            stroke(head,head-unit*7+side*3,color,width);
            stroke(head,head-unit*7-side*3,color,width);
        };
        const auto sparks = [&](qreal forward,qreal side,qreal height,QColor color,qreal extent,int count) {
            for (int i=0;i<count;++i) {
                const qreal angle = i*2.3999632297+qreal(e.serial%31)*0.13;
                const qreal distance = extent*(0.2+0.8*t)*(0.65+0.35*qreal(i%3)/2);
                const qreal f = forward+distance*(0.18+std::cos(angle));
                const qreal s = side+std::sin(angle)*distance*0.64;
                const qreal z = height+std::abs(std::sin(angle))*distance*0.16;
                stroke(at(f,s,z),at(f+std::cos(angle)*0.08,s+std::sin(angle)*0.05,z+0.03),color,1.5);
            }
        };
        if (layer == SkillEffectLayer::Ground) {
            // Open, broken ornamental arcs are spectacle, never hit/range UI.
            const qreal r = radius*(cast ? 0.38+0.16*t : 0.35+0.65*t);
            for (int i=0;i<3;++i)
                arc(0,0,0,r,r,i*2*Pi/3+t*0.3,Pi*0.42,primary,cast ? 1.0 : 1.6);
            if (!e.genericImpact) for (int i=1;i<layers;++i)
                arc(0,0,0,r*(1-qreal(i)*0.14),r*(1-qreal(i)*0.14),i*0.8,Pi*0.7,i%2 ? secondary : primary,0.8);
            // The leading rune makes the caster-facing side readable even for
            // otherwise radial support/whirlwind effects and self-target casts.
            stroke(at(r*0.70,-r*0.08),at(r*0.92,0),secondary,1.4);
            stroke(at(r*0.92,0),at(r*0.70,r*0.08),secondary,1.4);
            if (!cast && e.characterClass == 1 && !e.genericImpact && e.slot == 1) {
                for (int i=0;i<6;++i) {
                    const qreal angle = i*Pi/3;
                    stroke(at(-std::cos(angle)*r*0.3,-std::sin(angle)*r*0.3),
                           at(std::cos(angle)*r,std::sin(angle)*r),secondary,1.2);
                }
            }
            if (!cast && e.characterClass == 3 && !e.genericImpact && e.slot == 3) {
                QPolygonF seal;
                for (int i=0;i<5;++i) {
                    const qreal angle = -Pi/2+i*4*Pi/5;
                    seal << at(std::cos(angle)*r*0.8,std::sin(angle)*r*0.8);
                }
                polygon(seal,secondary,1.4);
            }
            p.restore(); return;
        }
        // Limit apparent size as before, while expressing the extent in world
        // units so orientation can affect projected widths and trail lengths.
        const qreal extent = std::clamp(radius*scale,qreal(12),qreal(110))/scale;
        if (e.genericImpact) {
            // Wire hits have no skill ID: keep only directional class fragments.
            sparks(0,0,0.48,primary,extent*0.45,std::min(particles,10));
            p.restore(); return;
        }
        if (cast) {
            // A hand preparation stays at the actor, not at an unconfirmed hit.
            const qreal handForward = 0.28;
            arc(handForward,0,0.48,0.26,0.18,t*1.75+e.slot*0.7,Pi*1.35,primary,1.6);
            sparks(handForward,0,0.48,secondary,0.20+layers*0.03,std::min(particles,7));
            if (e.characterClass == 2) arrow(at(-0.22,0,0.48),at(handForward,0,0.48),primary,1.5);
            if (e.characterClass == 3) stroke(at(-0.34,0,0.48),at(handForward,0,0.48),primary,2.2);
            p.restore(); return;
        }
        switch (e.characterClass) {
        case 0: // Warrior: forward cleave, turning sweep, warcry, execution.
            if (e.slot == 0 || e.slot == 3) {
                for (int i=0;i<layers;++i) {
                    const qreal r = extent*(0.48+i*0.10);
                    arc(0,0,0.48,r,r*0.70,-1.30+t*1.57,2.01,i%2 ? secondary : primary,3.2-i*0.4);
                }
                if (e.slot == 3) {
                    stroke(at(-extent*0.35,-extent*0.20,1.05),at(extent*0.35,extent*0.20,0.22),secondary,3);
                    stroke(at(-extent*0.35,extent*0.20,1.05),at(extent*0.35,-extent*0.20,0.22),primary,3);
                }
            } else if (e.slot == 1) {
                for (int i=0;i<layers+1;++i) {
                    const qreal r = extent*(0.4+0.13*i);
                    arc(0,0,0.34+i*0.06,r,r,t*4.54+i*1.66,3.84,i%2 ? secondary : primary,2);
                }
            } else {
                for (int i=0;i<3;++i) {
                    const qreal r = extent*(0.35+t*0.5+i*0.12);
                    arc(0,0,0.48+i*0.08,r,r,-1.31,2.62,i%2 ? secondary : primary,2);
                }
            }
            sparks(0,0,0.48,secondary,extent*0.7,particles); break;
        case 1: // Mage: directional fire trail, upright ice, restoration, meteor.
            if (e.slot == 0 || e.slot == 3) {
                const qreal flight = (1-t)*extent;
                const qreal fireForward = -flight*(e.slot==3 ? 0.24 : 0.70);
                const qreal fireHeight = 0.48+flight*(e.slot==3 ? 1.8 : 0.20);
                const QPointF fire = at(fireForward,0,fireHeight);
                stroke(at(fireForward-extent*0.30,0,fireHeight+extent*0.45),fire,primary,6);
                if (finite(fire)) {
                    p.setPen(QPen(secondary,2)); p.setBrush(QColor(primary.red(),primary.green(),primary.blue(),95));
                    const qreal r = (e.slot==3 ? 9 : 6)+layers*2;
                    p.drawEllipse(fire,r,r); p.setBrush(Qt::NoBrush);
                }
                sparks(0,0,0.48,primary,extent*0.8,particles);
            } else if (e.slot == 1) {
                for (int i=0;i<particles;++i) {
                    const qreal angle = i*2.39996;
                    const qreal spread = radius*(0.25+qreal(i%4)*0.15);
                    const qreal f = std::cos(angle)*spread,s = std::sin(angle)*spread;
                    const qreal height = 0.25+0.3*(1-t)+qreal(i%3)*0.09;
                    polygon(QPolygonF{at(f,s-0.09),at(f,s,height),at(f+0.06,s+0.12,0.04)},secondary,1,
                            QColor(primary.red(),primary.green(),primary.blue(),65));
                }
            } else {
                const qreal f = extent*0.16,z = 0.74+t*0.25;
                stroke(at(f,-0.28,z),at(f,0.28,z),secondary,3);
                stroke(at(f,0,z-0.28),at(f,0,z+0.28),primary,3);
                arc(0,0,0.42,extent*0.45,extent*0.30,t*2,Pi*1.4,primary,1.4);
                sparks(0,0,0.48,primary,extent*0.5,particles);
            }
            break;
        case 2: // Archer: aimed arrow, world-space fan, hawkeye, slanting rain.
            if (e.slot == 2) {
                const qreal f = extent*0.12,z = 0.65;
                const auto left = at(f,-extent*0.5,z),right = at(f,extent*0.5,z);
                const auto upper = at(f,0,z+extent*0.45),lower = at(f,0,z-extent*0.22);
                if (finite(left) && finite(right) && finite(upper) && finite(lower)) {
                    QPainterPath eye; eye.moveTo(left); eye.quadTo(upper,right); eye.quadTo(lower,left);
                    p.setPen(QPen(secondary,2)); p.drawPath(eye);
                }
                // The pupil is upright; its horizontal span follows the eye's
                // side plane rather than retaining a fixed screen-space width.
                arc(f,0,z,extent*0.07,extent*0.11,0,2*Pi,primary,1.6);
                sparks(0,0,0.48,primary,extent*0.6,particles);
            } else {
                const int count = e.slot == 0 ? layers : e.slot == 1 ? 3+layers*2 : particles;
                for (int i=0;i<count;++i) {
                    if (e.slot == 3) {
                        const qreal angle = i*2.39996;
                        const qreal f = std::cos(angle)*extent*0.55,s = std::sin(angle)*extent*0.55;
                        arrow(at(f-extent*0.30,s-extent*0.05,0.48+extent*(0.5+0.4*(1-t))),
                              at(f,s,0.48),i%2 ? secondary : primary);
                    } else {
                        const qreal offset = (i-qreal(count-1)/2)*0.17;
                        const qreal forward = std::cos(offset),side = std::sin(offset);
                        arrow(at(forward*extent*(-0.35+0.2*t),side*extent*(-0.35+0.2*t),0.48),
                              at(forward*extent*0.25,side*extent*0.25,0.48),i%2 ? secondary : primary);
                    }
                }
            }
            break;
        case 3: // Assassin: thrust, upright silhouettes trailing behind, poison, mark.
            if (e.slot == 0 || e.slot == 2) {
                for (int i=0;i<layers;++i) {
                    const qreal side = (i-qreal(layers-1)/2)*0.12;
                    arrow(at(-extent*0.6,side,0.48),at(extent*0.3,side,0.48),i%2 ? secondary : primary,2.2);
                }
                sparks(0,0,0.48,e.slot==2 ? QColor("#91d569") : secondary,extent*0.6,particles);
            } else if (e.slot == 1) {
                for (int i=0;i<layers+1;++i) {
                    const qreal f = -extent*(0.18+i*0.19);
                    // Upright head/body in a forward-positioned side/height
                    // plane: turn the trail and shoulder width, never gravity.
                    QPainterPath head;
                    bool valid = true;
                    for (int j=0;j<=24;++j) {
                        const qreal a = j*2*Pi/24;
                        const auto point = at(f,std::cos(a)*0.12,0.78+std::sin(a)*0.15);
                        if (!finite(point)) { valid = false; break; }
                        if (!j) head.moveTo(point); else head.lineTo(point);
                    }
                    if (valid) { p.setPen(QPen(i%2 ? secondary : primary,1.5)); p.drawPath(head); }
                    const QPolygonF body{at(f,-0.24,0.16),at(f,-0.18,0.54),at(f,0.18,0.54),at(f,0.24,0.16)};
                    if (std::all_of(body.cbegin(),body.cend(),[](QPointF point) { return finite(point); })) {
                        p.setPen(QPen(i%2 ? secondary : primary,1.5)); p.drawPolyline(body);
                    }
                }
            } else {
                const qreal f = extent*0.14;
                QPainterPath mark;
                for (int i=0;i<=48;++i) {
                    const qreal a = i*2*Pi/48;
                    const auto point = at(f,std::cos(a)*extent*0.34,0.62+std::sin(a)*extent*0.45);
                    if (!finite(point)) { mark = QPainterPath(); break; }
                    if (!i) mark.moveTo(point); else mark.lineTo(point);
                }
                p.setPen(QPen(secondary,2)); p.drawPath(mark);
                stroke(at(f,-extent*0.20,0.62+extent*0.30),at(f,extent*0.20,0.62-extent*0.20),primary,2.5);
                stroke(at(f,extent*0.20,0.62+extent*0.30),at(f,-extent*0.20,0.62-extent*0.20),primary,2.5);
                sparks(0,0,0.48,secondary,extent*0.6,particles);
            }
            break;
        }
        p.restore();
    }
};
} // namespace mmo::qtclient
