using UnityEngine;
using UnityEngine.PlayerLoop;
using UnityEngine.Rendering;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Timing marks for the OpenXR layer's frame breakdown (FrameBreakdown): render events whose
    /// data is the main thread's clock. The layer reads its own clock when Unity's render thread
    /// reaches a mark, and puts a GPU timestamp into the command stream there.
    ///
    /// The eye pass and the submit place their own marks. This class adds the ones that belong to
    /// Unity's part of the frame: right before and right after Unity's present
    /// (PostLateUpdate.PresentAfterDraw; the render thread executes the present between the two, in
    /// command order), and when the main thread has finished waiting for the previous present and
    /// starts the next frame (after TimeUpdate.WaitForLastPresentationAndUpdateTime).
    ///
    /// Timing IDXGISwapChain::Present directly would mean patching DXGI's shared vtable from inside
    /// the game, where the Steam overlay and capture tools hook it too, and Unity doesn't hand out
    /// its swapchain to code that isn't a Unity native plugin; the bracket measures the same span.
    /// </summary>
    internal static class RenderThreadMarks
    {
        private struct LiftoffStereoUpdateMark { }
        private struct LiftoffStereoPresentBeginMark { }
        private struct LiftoffStereoPresentEndMark { }

        private static CommandBuffer commands;

        /// <summary>Adds the marks around Unity's present and at the start of the frame's work.</summary>
        public static void Install()
        {
            bool update = PlayerLoopPasses.Insert<LiftoffStereoUpdateMark>(typeof(TimeUpdate), typeof(TimeUpdate.WaitForLastPresentationAndUpdateTime),
                                                                          true, MarkUpdateBegin);
            bool presentBegin = PlayerLoopPasses.Insert<LiftoffStereoPresentBeginMark>(typeof(PostLateUpdate), typeof(PostLateUpdate.PresentAfterDraw),
                                                                                      false, MarkPresentBegin);
            bool presentEnd = PlayerLoopPasses.Insert<LiftoffStereoPresentEndMark>(typeof(PostLateUpdate), typeof(PostLateUpdate.PresentAfterDraw),
                                                                                  true, MarkPresentEnd);
            if (!update || !presentBegin || !presentEnd)
            {
                // Not fatal: the layer folds a missing mark's segment into the one before it.
                Plugin.Log.LogWarning("Could not find Unity's present or frame start step; the frame breakdown in the log " +
                                      "counts the present and the main thread's wait in the segment before them.");
            }
        }

        /// <summary>Queues a timing mark on the render thread, in order with everything queued before it.</summary>
        public static void Mark(int eventId)
        {
            if (!LayerBridge.Loaded) return;
            if (commands == null) commands = new CommandBuffer { name = "Liftoff Stereo 3D timing" };
            commands.Clear();
            commands.IssuePluginEventAndData(LayerBridge.RenderEventAndDataFunc, eventId, LayerBridge.Timestamp());
            Graphics.ExecuteCommandBuffer(commands);
        }

        // Unity's steps run in 2D too; their marks only mean something between stereo submits.
        private static void MarkUpdateBegin() => MarkWhileStereo(LayerBridge.EventUpdateBegin);
        private static void MarkPresentBegin() => MarkWhileStereo(LayerBridge.EventPresentBegin);
        private static void MarkPresentEnd() => MarkWhileStereo(LayerBridge.EventPresentEnd);

        private static void MarkWhileStereo(int eventId)
        {
            if (StereoRenderer.StereoActive) Mark(eventId);
        }
    }
}
