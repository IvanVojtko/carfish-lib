#pragma once

#include <QString>
#include <QVector>

// Turn-by-turn guidance for the car's instrument cluster
// (NavigationStatusService). The application's navigation engine fills a
// NavigationUpdate and passes it to Session::updateNavigation() whenever the
// guidance changes; the session rate-limits, picks the message set the head
// unit understands and clears the cluster when guidance ends.
namespace carfish {

// Android Auto maneuver types (the same values as the Car App Library's
// Maneuver.TYPE_* constants).
enum NavigationType {
    NavUnknown = 0,
    NavDepart = 1,
    NavNameChange = 2,
    NavKeepLeft = 3,
    NavKeepRight = 4,
    NavTurnSlightLeft = 5,
    NavTurnSlightRight = 6,
    NavTurnNormalLeft = 7,
    NavTurnNormalRight = 8,
    NavTurnSharpLeft = 9,
    NavTurnSharpRight = 10,
    NavUTurnLeft = 11,
    NavUTurnRight = 12,
    NavOnRampSlightLeft = 13,
    NavOnRampSlightRight = 14,
    NavOnRampNormalLeft = 15,
    NavOnRampNormalRight = 16,
    NavOnRampSharpLeft = 17,
    NavOnRampSharpRight = 18,
    NavOnRampUTurnLeft = 19,
    NavOnRampUTurnRight = 20,
    NavOffRampSlightLeft = 21,
    NavOffRampSlightRight = 22,
    NavOffRampNormalLeft = 23,
    NavOffRampNormalRight = 24,
    NavForkLeft = 25,
    NavForkRight = 26,
    NavMergeLeft = 27,
    NavMergeRight = 28,
    NavMergeSideUnspecified = 29,
    NavRoundaboutEnter = 30,
    NavRoundaboutExit = 31,
    NavRoundaboutEnterAndExitCw = 32,
    NavRoundaboutEnterAndExitCwWithAngle = 33,
    NavRoundaboutEnterAndExitCcw = 34,
    NavRoundaboutEnterAndExitCcwWithAngle = 35,
    NavStraight = 36,
    NavFerryBoat = 37,
    NavFerryTrain = 38,
    NavDestination = 39,
    NavDestinationStraight = 40,
    NavDestinationLeft = 41,
    NavDestinationRight = 42,
};

// Lane arrow shapes for NavigationUpdate::LaneDirection::shape.
enum LaneShape {
    LaneUnknown = 0,
    LaneStraight = 1,
    LaneSlightLeft = 2,
    LaneSlightRight = 3,
    LaneNormalLeft = 4,
    LaneNormalRight = 5,
    LaneSharpLeft = 6,
    LaneSharpRight = 7,
    LaneUTurnLeft = 8,
    LaneUTurnRight = 9,
};

struct NavigationUpdate {
    struct LaneDirection {
        int shape = LaneUnknown;   // LaneShape
        bool highlighted = false;  // a lane the driver should use
    };
    struct Step {
        int type = NavUnknown;     // NavigationType
        int roundaboutExit = 0;    // exit number, 0 = not a roundabout
        QString road;              // road the maneuver leads onto
        QString text;              // written cue ("Turn left onto Main Street")
        QVector<QVector<LaneDirection>> lanes; // left to right, each a set of arrows
    };

    bool active = false;     // guidance running; false clears the cluster
    bool rerouting = false;  // off route, a new route is being calculated
    QString instruction;     // cue for the next maneuver (older head units show it)
    QString road;            // the road the car is on now
    QString destination;     // destination label / address
    int stepMeters = 0;      // distance to the next maneuver
    int remainingMeters = 0; // distance to the destination
    int remainingSeconds = 0;
    QString eta;             // arrival time as shown to the driver, e.g. "15:42"
    QVector<Step> steps;     // upcoming maneuvers, first = the one stepMeters is to (up to 3 are sent)
};

} // namespace carfish
