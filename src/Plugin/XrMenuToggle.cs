using System;
using System.Text;
using HarmonyLib;
using TMPro;
using UnityEngine;
using UnityEngine.UI;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Adds a "Stereoscopic 3D" toggle to Options > XR goggles, directly below the screen
    /// position slider, by cloning the game's own XR goggles toggle row. It sits in the panel
    /// the game shows only while the headset shows the game.
    /// </summary>
    [HarmonyPatch(typeof(XRGogglesOptionsMenu))]
    internal static class XrMenuToggle
    {
        public const string Label = "Stereoscopic 3D";
        public const string Tooltip = "Shows the game in 3D in the XR headset: each eye gets its own view. " +
                                      "Costs about one extra frame of rendering. Menus stay 2D.";

        public const string SliderLabel = "3D Effect Strength";
        public const string SliderTooltip = "How strong the depth looks. 100% places the eye cameras at a human eye distance; " +
                                            "higher values exaggerate depth, lower values flatten it.";

        private static Toggle toggle;
        private static GameObject sliderRow;
        private static Slider strengthSlider;
        private static SliderDiscreteNumber strengthLabel;
        private static bool dumpedHierarchy;

        [HarmonyPostfix]
        [HarmonyPatch("Awake")]
        private static void AwakePostfix(XRGogglesOptionsMenu __instance)
        {
            try
            {
                // The game deactivates the menu when XR goggles aren't supported at all.
                if (!__instance.gameObject.activeSelf) return;
                AddToggle(__instance);
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not add the Stereoscopic 3D toggle to the XR goggles menu: " + e);
            }
        }

        [HarmonyPostfix]
        [HarmonyPatch("UpdateXRGoggles")]
        private static void UpdatePostfix()
        {
            Sync();
        }

        public static void Sync()
        {
            if (toggle != null) toggle.SetIsOnWithoutNotify(Plugin.StereoEnabled.Value);
            if (sliderRow != null)
            {
                bool show = Plugin.StereoEnabled.Value;
                if (sliderRow.activeSelf != show)
                {
                    sliderRow.SetActive(show);
                    if (sliderRow.transform.parent is RectTransform parent) LayoutRebuilder.MarkLayoutForRebuild(parent);
                }
            }
            if (strengthSlider != null && !Mathf.Approximately(strengthSlider.value, Plugin.EffectStrength.Value))
            {
                strengthSlider.SetValueWithoutNotify(Plugin.EffectStrength.Value);
                UpdateStrengthLabel();
            }
        }

        private static void UpdateStrengthLabel()
        {
            if (strengthLabel != null && strengthLabel.isActiveAndEnabled) strengthLabel.UpdateLabelText();
        }

        private static void AddToggle(XRGogglesOptionsMenu menu)
        {
            var fields = Traverse.Create(menu);
            Toggle source = fields.Field<Toggle>("toggleXRGoggles").Value;
            GameObject settingsPanel = fields.Field<GameObject>("panelXRGoggleSettings").Value;
            Slider anchorSlider = fields.Field<Slider>("sliderXRScreenVerticalOffset").Value;
            if (source == null || settingsPanel == null || anchorSlider == null)
            {
                Plugin.Log.LogError("The XR goggles menu doesn't have the expected toggle, settings panel and slider; no Stereoscopic 3D toggle added.");
                return;
            }

            if (Plugin.DumpMenu.Value && !dumpedHierarchy)
            {
                dumpedHierarchy = true;
                Plugin.Log.LogInfo("XR goggles menu hierarchy:\n" + Describe(menu.transform, 0));
            }

            // The row that holds the game's toggle: climb until the parent lays out rows, but never
            // so far that the row would contain the settings panel.
            Transform sourceRow = source.transform;
            while (sourceRow.parent != null && sourceRow.parent.GetComponent<LayoutGroup>() == null &&
                   !settingsPanel.transform.IsChildOf(sourceRow.parent))
            {
                sourceRow = sourceRow.parent;
            }

            // The block of the vertical position slider (header + slider): the settings panel's child
            // that contains it. If the slider isn't inside the panel, fall back to its nearest layout row.
            Transform anchorRow = anchorSlider.transform;
            if (anchorRow.IsChildOf(settingsPanel.transform))
            {
                while (anchorRow.parent != settingsPanel.transform) anchorRow = anchorRow.parent;
            }
            else
            {
                while (anchorRow.parent != null && anchorRow.parent.GetComponent<LayoutGroup>() == null)
                {
                    anchorRow = anchorRow.parent;
                }
            }
            Transform container = anchorRow.parent;

            GameObject row = UnityEngine.Object.Instantiate(sourceRow.gameObject, container, false);
            row.name = "Stereo3DToggle";
            row.transform.SetSiblingIndex(anchorRow.GetSiblingIndex() + 1);
            row.SetActive(true);

            if (container.GetComponent<LayoutGroup>() == null)
            {
                // No layout group: place the row by hand, one row height below the slider row.
                var rowRect = row.transform as RectTransform;
                var anchorRect = anchorRow as RectTransform;
                if (rowRect != null && anchorRect != null)
                {
                    rowRect.anchorMin = anchorRect.anchorMin;
                    rowRect.anchorMax = anchorRect.anchorMax;
                    rowRect.pivot = anchorRect.pivot;
                    rowRect.anchoredPosition = anchorRect.anchoredPosition - new Vector2(0f, anchorRect.rect.height);
                }
            }

            // Localization would put the original label back; tooltips would show the original text.
            foreach (Component component in row.GetComponentsInChildren<Component>(true))
            {
                if (component == null) continue;
                string typeName = component.GetType().FullName ?? "";
                if (typeName.StartsWith("I2.Loc.Localize", StringComparison.Ordinal))
                {
                    UnityEngine.Object.DestroyImmediate(component);
                }
            }
            foreach (Text text in row.GetComponentsInChildren<Text>(true))
            {
                if (!string.IsNullOrEmpty(text.text)) text.text = Label;
            }
            foreach (TMP_Text text in row.GetComponentsInChildren<TMP_Text>(true))
            {
                if (!string.IsNullOrEmpty(text.text)) text.text = Label;
            }
            foreach (ToolTipTrigger trigger in row.GetComponentsInChildren<ToolTipTrigger>(true))
            {
                var t = Traverse.Create(trigger);
                t.Field("textSource").SetValue(ToolTipTrigger.TextSource.FromScript);
                t.Field("scriptSourceText").SetValue(Tooltip);
            }

            toggle = row.GetComponentInChildren<Toggle>(true);
            if (toggle == null)
            {
                Plugin.Log.LogError("The cloned XR goggles row has no Toggle; removing it.");
                UnityEngine.Object.Destroy(row);
                return;
            }
            toggle.onValueChanged = new Toggle.ToggleEvent();  // drop listeners copied from the original
            toggle.interactable = true;
            toggle.SetIsOnWithoutNotify(Plugin.StereoEnabled.Value);
            toggle.onValueChanged.AddListener(isOn => Plugin.StereoEnabled.Value = isOn);
            LinkNavigation(anchorSlider, toggle);

            try
            {
                AddStrengthSlider(anchorRow, row.transform, toggle);
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not add the 3D Effect Strength slider: " + e);
            }
            Sync();

            if (container is RectTransform containerRect) LayoutRebuilder.MarkLayoutForRebuild(containerRect);
            Plugin.Log.LogInfo($"Added the Stereoscopic 3D toggle below '{anchorRow.name}' in '{container.name}'.");
        }

        /// <summary>
        /// Clones the game's vertical position slider block (header + slider with its number label)
        /// and places it below the toggle row, shown only while stereo 3D is on.
        /// </summary>
        private static void AddStrengthSlider(Transform sliderBlock, Transform toggleRow, Toggle above)
        {
            GameObject block = UnityEngine.Object.Instantiate(sliderBlock.gameObject, toggleRow.parent, false);
            block.name = "Stereo3DStrengthSlider";
            block.transform.SetSiblingIndex(toggleRow.GetSiblingIndex() + 1);

            foreach (Component component in block.GetComponentsInChildren<Component>(true))
            {
                if (component == null) continue;
                string typeName = component.GetType().FullName ?? "";
                if (typeName.StartsWith("I2.Loc.Localize", StringComparison.Ordinal)) UnityEngine.Object.DestroyImmediate(component);
            }

            strengthSlider = block.GetComponentInChildren<Slider>(true);
            if (strengthSlider == null)
            {
                Plugin.Log.LogError("The cloned slider block has no Slider; removing it.");
                UnityEngine.Object.Destroy(block);
                return;
            }

            // Header: the block's own header field if it has one, else any text outside the slider.
            Text header = null;
            SliderUIBlock uiBlock = block.GetComponentInChildren<SliderUIBlock>(true);
            if (uiBlock != null) header = Traverse.Create(uiBlock).Field<Text>("header").Value;
            if (header == null)
            {
                foreach (Text text in block.GetComponentsInChildren<Text>(true))
                {
                    if (!text.transform.IsChildOf(strengthSlider.transform)) { header = text; break; }
                }
            }
            if (header != null) header.text = SliderLabel;

            foreach (ToolTipTrigger trigger in block.GetComponentsInChildren<ToolTipTrigger>(true))
            {
                var t = Traverse.Create(trigger);
                t.Field("textSource").SetValue(ToolTipTrigger.TextSource.FromScript);
                t.Field("scriptSourceText").SetValue(SliderTooltip);
            }

            strengthSlider.onValueChanged = new Slider.SliderEvent();  // the number label adds its listener in Start
            strengthSlider.interactable = true;
            strengthSlider.wholeNumbers = true;
            strengthSlider.minValue = 0f;
            strengthSlider.maxValue = Plugin.MaxEffectStrength;
            strengthSlider.SetValueWithoutNotify(Plugin.EffectStrength.Value);
            strengthSlider.onValueChanged.AddListener(value => Plugin.EffectStrength.Value = Mathf.Round(value));

            strengthLabel = block.GetComponentInChildren<SliderDiscreteNumber>(true);
            if (strengthLabel != null)
            {
                var label = Traverse.Create(strengthLabel);
                label.Field("isPercentage").SetValue(false);
                label.Field("suffix").SetValue("%");
            }

            LinkNavigation(above, strengthSlider);
            sliderRow = block;
            block.SetActive(Plugin.StereoEnabled.Value);
            Plugin.Log.LogInfo("Added the 3D Effect Strength slider below the Stereoscopic 3D toggle.");
        }

        // Keep controller/radio navigation working: slider -> new toggle -> whatever came after the slider.
        private static void LinkNavigation(Selectable above, Selectable added)
        {
            Navigation aboveNav = above.navigation;
            if (aboveNav.mode != Navigation.Mode.Explicit)
            {
                Navigation automatic = added.navigation;
                automatic.mode = aboveNav.mode;
                added.navigation = automatic;
                return;
            }
            Selectable below = aboveNav.selectOnDown;
            Navigation addedNav = added.navigation;
            addedNav.mode = Navigation.Mode.Explicit;
            addedNav.selectOnUp = above;
            addedNav.selectOnDown = below;
            addedNav.selectOnLeft = null;
            addedNav.selectOnRight = null;
            added.navigation = addedNav;

            aboveNav.selectOnDown = added;
            above.navigation = aboveNav;
            if (below != null)
            {
                Navigation belowNav = below.navigation;
                if (belowNav.mode == Navigation.Mode.Explicit && belowNav.selectOnUp == above)
                {
                    belowNav.selectOnUp = added;
                    below.navigation = belowNav;
                }
            }
        }

        private static string Describe(Transform t, int depth)
        {
            var sb = new StringBuilder();
            sb.Append(' ', depth * 2).Append(t.name).Append(t.gameObject.activeSelf ? "" : " (inactive)").Append(" :");
            foreach (Component c in t.GetComponents<Component>())
            {
                if (c == null || c is Transform) continue;
                sb.Append(' ').Append(c.GetType().Name);
                if (c is Text text) sb.Append("=\"").Append(text.text).Append('"');
                if (c is TMP_Text tmp) sb.Append("=\"").Append(tmp.text).Append('"');
            }
            sb.Append('\n');
            if (depth < 12)
            {
                foreach (Transform child in t) sb.Append(Describe(child, depth + 1));
            }
            return sb.ToString();
        }
    }
}
