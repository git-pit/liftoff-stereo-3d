using System;
using System.Collections.Generic;
using UnityEngine.LowLevel;

namespace LiftoffStereo3D
{
    /// <summary>Adds the plugin's own steps to Unity's player loop, next to one of Unity's steps.</summary>
    internal static class PlayerLoopPasses
    {
        /// <summary>
        /// Inserts a step of type TPass right before (or after) the step <paramref name="anchor"/>
        /// of the phase <paramref name="phase"/>. False if the player loop has no such step.
        /// </summary>
        public static bool Insert<TPass>(Type phase, Type anchor, bool after, PlayerLoopSystem.UpdateFunction update)
        {
            PlayerLoopSystem root = PlayerLoop.GetCurrentPlayerLoop();
            for (int i = 0; i < root.subSystemList.Length; i++)
            {
                if (root.subSystemList[i].type != phase) continue;
                PlayerLoopSystem found = root.subSystemList[i];
                var systems = new List<PlayerLoopSystem>(found.subSystemList);
                int index = systems.FindIndex(sys => sys.type == anchor);
                if (index < 0) return false;
                systems.Insert(after ? index + 1 : index, new PlayerLoopSystem { type = typeof(TPass), updateDelegate = update });
                found.subSystemList = systems.ToArray();
                root.subSystemList[i] = found;
                PlayerLoop.SetPlayerLoop(root);
                return true;
            }
            return false;
        }
    }
}
