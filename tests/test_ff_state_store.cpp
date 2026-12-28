#include <stdio.h>

#include "CKFFStateStore.h"

static int g_failures = 0;

#define Check(cond, msg) do { if (!(cond)) { printf("FAIL: %s\n", msg); ++g_failures; } } while (0)

static void ViewProjectionRebuildsOnceThenCaches()
{
    CKFFStateStore s;
    s.Reset();
    s.Projection.SetIdentity();
    s.View.SetIdentity();
    s.MarkViewProjectionDirty();
    Check(s.EnsureViewProjection() == TRUE, "first ensure must rebuild");
    Check(s.EnsureViewProjection() == FALSE, "second ensure must hit cache");
    s.MarkViewProjectionDirty();
    Check(s.EnsureViewProjection() == TRUE, "dirty must force rebuild");
}

static void ViewProjectionRoundsOnlyAfterAccumulation()
{
    CKFFStateStore s;
    s.Reset();
    s.View.SetIdentity();
    s.Projection.SetIdentity();
    s.View[0][0] = 16777216.0f;
    s.View[0][1] = 1.0f;
    s.View[0][2] = -16777216.0f;
    s.Projection[1][0] = 1.0f;
    s.Projection[2][0] = 1.0f;
    s.MarkViewProjectionDirty();
    s.EnsureViewProjection();
    Check(s.ViewProjection()[0][0] == 1.0f, "preserve low bits when view and projection terms cancel");
}

int main()
{
    ViewProjectionRoundsOnlyAfterAccumulation();
    ViewProjectionRebuildsOnceThenCaches();
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
