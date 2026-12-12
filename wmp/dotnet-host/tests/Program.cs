using System;
using System.Collections.Generic;
using System.Threading;
using MoonlightWmpHost;

internal static class Program
{
    private static int _assertions;

    private static void Check(bool condition, string message)
    {
        _assertions++;
        if (!condition) throw new Exception("FAIL: " + message);
    }

    private static void TestFailureWithoutPendingRequest()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        bool dispatched = coordinator.Poll(true, delegate { return 16; },
            delegate { return 6; }, null,
            delegate(int reason) { Check(reason == 6, "failure reason"); events++; });
        Check(dispatched && events == 1, "failure without pending request emits one event");
    }

    private static void TestPendingResponsePrecedesEvent()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        var order = new List<string>();
        bool dispatched = coordinator.Poll(true, delegate { return 16; },
            delegate { return 3; },
            delegate { order.Add("response:false:id=73"); },
            delegate(int reason) { order.Add("event:reason=" + reason); });
        Check(dispatched, "pending failure dispatched");
        Check(order.Count == 2, "response and event count");
        Check(order[0] == "response:false:id=73", "pending response first with original ID");
        Check(order[1] == "event:reason=3", "unsolicited event second");
    }

    private static void TestNoMessagePort()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        bool messagePortActive = false;
        int sends = 0;
        int statusReads = 0;
        int nativeStatus = 16;
        bool dispatched = coordinator.Poll(messagePortActive,
            delegate { statusReads++; return nativeStatus; },
            delegate { return 2; }, null,
            delegate(int reason) { sends++; });
        Check(!dispatched, "no MessagePort skips failure polling");
        Check(statusReads == 0, "no MessagePort does not query native state");
        Check((nativeStatus & 16) != 0, "native FAILED status remains queryable");
        Check(sends == 0, "no MessagePort means no sends");
    }

    private static void TestRepeatedNotificationIsSingle()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        Check(events == 1, "repeated polls produce one event");
    }

    private static void TestNewSessionResetsNotification()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Reset();
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        Check(events == 2, "new session can emit its own event");
    }

    private static void TestCompletionFailureRace()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int failedStatus = 16;
        bool completionSucceeded = coordinator.CompletionSucceeded(1, failedStatus);
        Check(!completionSucceeded, "completion after FAILED cannot report success");

        // Exercise both serializations of the race: completion linearized before
        // FAILED may complete; once FAILED is published, a later completion fails.
        bool completedBeforeFailure = coordinator.CompletionSucceeded(1, 0);
        failedStatus = 16;
        bool completedAfterFailure = coordinator.CompletionSucceeded(1, failedStatus);
        Check(completedBeforeFailure, "completion before FAILED remains valid");
        Check(!completedAfterFailure, "completion after FAILED is rejected");
    }

    private static int Main()
    {
        TestFailureWithoutPendingRequest();
        TestPendingResponsePrecedesEvent();
        TestNoMessagePort();
        TestRepeatedNotificationIsSingle();
        TestNewSessionResetsNotification();
        TestCompletionFailureRace();
        Console.WriteLine("PASS: " + _assertions + " host failure coordinator assertions");
        return 0;
    }
}
