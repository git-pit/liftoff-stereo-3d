using System;
using System.Collections.Generic;
using System.Text;
using HarmonyLib;
using TMPro;
using UnityEngine;
using UnityEngine.UI;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Adds a "Stereoscopic 3D" toggle to Options > XR goggles, directly below the screen
    /// position slider, by cloning the game's own XR goggles toggle row, then the 3D Effect
    /// Strength, Headset Detail (LOD), XR Resolution and XR Aspect sliders below it, cloned from the screen position
    /// slider. They sit in the panel the game shows only while the headset shows the game.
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

        public const string ResolutionLabel = "XR Resolution";
        public const string ResolutionTooltip = "Size of each eye's image in the headset. Monitor: the game window's size, each eye squeezed to half its width. " +
                                                "Other sizes set the game window to one eye's size while the goggles show the game, and put it back afterwards. " +
                                                "Larger is sharper and costs more GPU time.";

        public const string AspectLabel = "XR Aspect";
        public const string AspectTooltip = "Shape of each eye's image, and of the screen in the headset, with an XR Resolution.";
        public const string LodLabel = "Headset Detail (LOD)";
        public const string LodTooltip = "How soon buildings and props switch to simpler models in the headset. Game: the quality preset's own. " +
                                         "Lower values cut the CPU's draw-call work; 0.5 holds 120 fps in busy areas.";

        /// <summary>The LOD slider's steps, left to right; 0 keeps the game's LOD bias (Performance.EyeLodBias).</summary>
        public static readonly float[] LodSteps = { 0.25f, 0.35f, 0.5f, 0.75f, 0f };

        private static Toggle toggle;
        private static GameObject sliderRow;
        private static Slider strengthSlider;
        private static SliderDiscreteNumber strengthLabel;
        private static GameObject resolutionRow, aspectRow;
        private static Slider resolutionSlider, aspectSlider;
        private static Text resolutionText, aspectText;
        private static int shownHeight = -1;
        private static string shownAspect;
        private static bool resolutionTextPlaced, aspectTextPlaced;
        private static GameObject lodRow;
        private static Slider lodSlider;
        private static Text lodText;
        private static float shownLod = float.NaN;
        private static bool lodTextPlaced;
        private static bool dumpedHierarchy;

        // Controller/keyboard navigation: the game's slider above the toggle, what came after it, and
        // whether the menu links its rows explicitly. Our rows are relinked whenever one shows or hides.
        private static Selectable navAbove, navBelow;
        private static bool explicitNavigation, belowLinksUp;
        private static readonly List<Selectable> navChain = new List<Selectable>();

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
            bool relink = SetShown(sliderRow, Plugin.StereoEnabled.Value);
            relink |= SetShown(lodRow, Plugin.StereoEnabled.Value);
            relink |= SetShown(aspectRow, Plugin.XrResolutionHeight.Value > 0);
            if (relink) RelinkNavigation();
            if (strengthSlider != null && !Mathf.Approximately(strengthSlider.value, Plugin.EffectStrength.Value))
            {
                strengthSlider.SetValueWithoutNotify(Plugin.EffectStrength.Value);
                UpdateStrengthLabel();
            }
            SyncXrSliders();
        }

        // Returns whether the row's visibility changed.
        private static bool SetShown(GameObject row, bool show)
        {
            if (row == null || row.activeSelf == show) return false;
            row.SetActive(show);
            if (row.transform.parent is RectTransform parent) LayoutRebuilder.MarkLayoutForRebuild(parent);
            return true;
        }

        // New values and label strings only when a setting changed. A label is placed once it is
        // shown (placing needs its layout), which may be at a later Sync.
        private static void SyncXrSliders()
        {
            int height = Plugin.XrResolutionHeight.Value;
            string aspect = Plugin.XrAspect.Value;
            if (height != shownHeight || aspect != shownAspect)
            {
                shownHeight = height;
                shownAspect = aspect;
                resolutionTextPlaced = aspectTextPlaced = false;
                if (resolutionSlider != null) resolutionSlider.SetValueWithoutNotify(Mathf.Max(0, Array.IndexOf(XrResolution.Heights, height)));
                if (resolutionText != null) resolutionText.text = XrResolution.Label(height);
                if (aspectSlider != null) aspectSlider.SetValueWithoutNotify(Mathf.Max(0, Array.IndexOf(XrResolution.Aspects, aspect)));
                if (aspectText != null) aspectText.text = aspect;
            }
            if (!resolutionTextPlaced) resolutionTextPlaced = PlaceValueText(resolutionText, resolutionSlider);
            if (!aspectTextPlaced) aspectTextPlaced = PlaceValueText(aspectText, aspectSlider);

            float lod = Plugin.EyeLodBias.Value;
            if (lod != shownLod)
            {
                shownLod = lod;
                lodTextPlaced = false;
                if (lodSlider != null) lodSlider.SetValueWithoutNotify(LodStepOf(lod));
                if (lodText != null) lodText.text = LodText(lod);
            }
            if (!lodTextPlaced) lodTextPlaced = PlaceValueText(lodText, lodSlider);
        }

        // The step nearest a configured value (the config may hold one between steps).
        private static int LodStepOf(float lodBias)
        {
            if (lodBias <= 0f) return Array.IndexOf(LodSteps, 0f);
            int best = 0;
            for (int i = 1; i < LodSteps.Length; i++)
            {
                if (LodSteps[i] > 0f && Mathf.Abs(LodSteps[i] - lodBias) < Mathf.Abs(LodSteps[best] - lodBias)) best = i;
            }
            return best;
        }

        private static string LodText(float lodBias) => lodBias <= 0f ? "Game" : lodBias.ToString("0.##", System.Globalization.CultureInfo.InvariantCulture);

        // The game's number label (SliderDiscreteNumber) can only show numbers, so its text is
        // written here and placed the way it places it: shifted against the handle so it stays
        // inside the slider. Returns false while the label isn't shown (nothing to lay out).
        private static bool PlaceValueText(Text text, Slider slider)
        {
            if (text == null || slider == null) return true;
            if (!text.isActiveAndEnabled) return false;
            RectTransform rect = text.rectTransform;
            LayoutRebuilder.ForceRebuildLayoutImmediate(rect);
            float half = rect.rect.width * 0.5f;
            rect.anchoredPosition = new Vector2(Mathf.Lerp(half, -half, slider.normalizedValue), rect.anchoredPosition.y);
            return true;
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
            navAbove = anchorSlider;
            explicitNavigation = anchorSlider.navigation.mode == Navigation.Mode.Explicit;
            navBelow = explicitNavigation ? anchorSlider.navigation.selectOnDown : null;
            belowLinksUp = navBelow != null && navBelow.navigation.mode == Navigation.Mode.Explicit && navBelow.navigation.selectOnUp == anchorSlider;

            Transform after = row.transform;
            try
            {
                after = AddStrengthSlider(anchorRow, after) ?? after;
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not add the 3D Effect Strength slider: " + e);
            }
            try
            {
                after = AddLodSlider(anchorRow, after) ?? after;
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not add the Headset Detail (LOD) slider: " + e);
            }
            try
            {
                AddXrSliders(anchorRow, after);
            }
            catch (Exception e)
            {
                Plugin.Log.LogError("Could not add the XR Resolution and XR Aspect sliders: " + e);
            }
            shownHeight = -1;  // the new sliders need their values and labels
            shownLod = float.NaN;
            Sync();
            RelinkNavigation();

            if (container is RectTransform containerRect) LayoutRebuilder.MarkLayoutForRebuild(containerRect);
            Plugin.Log.LogInfo($"Added the Stereoscopic 3D toggle below '{anchorRow.name}' in '{container.name}'.");
        }

        /// <summary>
        /// The 3D Effect Strength slider, below the toggle row, shown only while stereo 3D is on.
        /// Returns its block, or null.
        /// </summary>
        private static Transform AddStrengthSlider(Transform sliderBlock, Transform after)
        {
            GameObject block = CloneSliderBlock(sliderBlock, after, "Stereo3DStrengthSlider", SliderLabel, SliderTooltip, out strengthSlider);
            if (block == null) return null;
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

            sliderRow = block;
            block.SetActive(Plugin.StereoEnabled.Value);
            Plugin.Log.LogInfo("Added the 3D Effect Strength slider below the Stereoscopic 3D toggle.");
            return block.transform;
        }

        /// <summary>
        /// The Headset Detail (LOD) slider (Performance.EyeLodBias in steps), below the strength
        /// slider and like it shown only while stereo 3D is on: the eye renders are what it changes.
        /// Returns its block, or null.
        /// </summary>
        private static Transform AddLodSlider(Transform sliderBlock, Transform after)
        {
            lodRow = CloneSliderBlock(sliderBlock, after, "Stereo3DLodSlider", LodLabel, LodTooltip, out lodSlider);
            if (lodRow == null) return null;
            lodText = ValueTextOf(lodRow);
            lodSlider.minValue = 0f;
            lodSlider.maxValue = LodSteps.Length - 1;
            lodSlider.onValueChanged.AddListener(value => Plugin.EyeLodBias.Value = LodSteps[Step(value, LodSteps.Length)]);
            lodRow.SetActive(Plugin.StereoEnabled.Value);
            Plugin.Log.LogInfo("Added the Headset Detail (LOD) slider.");
            return lodRow.transform;
        }

        /// <summary>
        /// The XR Resolution (Monitor, 480p ... 2160p) and XR Aspect (4:3, 16:9, 21:9) sliders, in
        /// steps. Shown with the goggles settings even while stereo 3D is off: they size the 2D
        /// image in the headset too. XR Aspect only with an XR Resolution.
        /// </summary>
        private static void AddXrSliders(Transform sliderBlock, Transform after)
        {
            resolutionRow = CloneSliderBlock(sliderBlock, after, "Stereo3DXrResolutionSlider", ResolutionLabel, ResolutionTooltip, out resolutionSlider);
            if (resolutionRow == null) return;
            resolutionText = ValueTextOf(resolutionRow);
            resolutionSlider.minValue = 0f;
            resolutionSlider.maxValue = XrResolution.Heights.Length - 1;
            resolutionSlider.onValueChanged.AddListener(value => Plugin.XrResolutionHeight.Value = XrResolution.Heights[Step(value, XrResolution.Heights.Length)]);
            resolutionRow.SetActive(true);

            aspectRow = CloneSliderBlock(sliderBlock, resolutionRow.transform, "Stereo3DXrAspectSlider", AspectLabel, AspectTooltip, out aspectSlider);
            if (aspectRow == null) return;
            aspectText = ValueTextOf(aspectRow);
            aspectSlider.minValue = 0f;
            aspectSlider.maxValue = XrResolution.Aspects.Length - 1;
            aspectSlider.onValueChanged.AddListener(value => Plugin.XrAspect.Value = XrResolution.Aspects[Step(value, XrResolution.Aspects.Length)]);
            aspectRow.SetActive(Plugin.XrResolutionHeight.Value > 0);
            Plugin.Log.LogInfo("Added the XR Resolution and XR Aspect sliders.");
        }

        private static int Step(float value, int count) => Mathf.Clamp(Mathf.RoundToInt(value), 0, count - 1);

        // The game's number label, switched off (its Start would subscribe it to the slider and
        // overwrite the text with a number): its Text shows our value instead.
        private static Text ValueTextOf(GameObject block)
        {
            SliderDiscreteNumber number = block.GetComponentInChildren<SliderDiscreteNumber>(true);
            if (number == null) return null;
            number.enabled = false;
            return Traverse.Create(number).Field<Text>("txt").Value;
        }

        /// <summary>
        /// Clones the game's vertical position slider block (header + slider with its number label),
        /// places it below after, and gives it a header and tooltip. The slider has no listeners
        /// and steps in whole numbers. Returns null (logged) if the clone has no slider.
        /// </summary>
        private static GameObject CloneSliderBlock(Transform sliderBlock, Transform after, string name, string label, string tooltip, out Slider slider)
        {
            GameObject block = UnityEngine.Object.Instantiate(sliderBlock.gameObject, after.parent, false);
            block.name = name;
            block.transform.SetSiblingIndex(after.GetSiblingIndex() + 1);

            foreach (Component component in block.GetComponentsInChildren<Component>(true))
            {
                if (component == null) continue;
                string typeName = component.GetType().FullName ?? "";
                if (typeName.StartsWith("I2.Loc.Localize", StringComparison.Ordinal)) UnityEngine.Object.DestroyImmediate(component);
            }

            slider = block.GetComponentInChildren<Slider>(true);
            if (slider == null)
            {
                Plugin.Log.LogError($"The cloned slider block for {label} has no Slider; removing it.");
                UnityEngine.Object.Destroy(block);
                return null;
            }

            // Header: the block's own header field if it has one, else any text outside the slider.
            Text header = null;
            SliderUIBlock uiBlock = block.GetComponentInChildren<SliderUIBlock>(true);
            if (uiBlock != null) header = Traverse.Create(uiBlock).Field<Text>("header").Value;
            if (header == null)
            {
                foreach (Text text in block.GetComponentsInChildren<Text>(true))
                {
                    if (!text.transform.IsChildOf(slider.transform)) { header = text; break; }
                }
            }
            if (header != null) header.text = label;

            foreach (ToolTipTrigger trigger in block.GetComponentsInChildren<ToolTipTrigger>(true))
            {
                var t = Traverse.Create(trigger);
                t.Field("textSource").SetValue(ToolTipTrigger.TextSource.FromScript);
                t.Field("scriptSourceText").SetValue(tooltip);
            }

            slider.onValueChanged = new Slider.SliderEvent();  // a number label adds its listener in Start
            slider.interactable = true;
            slider.wholeNumbers = true;
            return block;
        }

        /// <summary>
        /// Keeps controller/keyboard navigation working through the shown rows: the game's slider,
        /// the toggle, each of our shown sliders, then whatever came after the game's slider.
        /// </summary>
        private static void RelinkNavigation()
        {
            if (navAbove == null || toggle == null) return;
            navChain.Clear();
            navChain.Add(navAbove);
            navChain.Add(toggle);
            AddIfShown(strengthSlider, sliderRow);
            AddIfShown(lodSlider, lodRow);
            AddIfShown(resolutionSlider, resolutionRow);
            AddIfShown(aspectSlider, aspectRow);

            if (!explicitNavigation)
            {
                for (int i = 1; i < navChain.Count; i++)
                {
                    Navigation automatic = navChain[i].navigation;
                    automatic.mode = navAbove.navigation.mode;
                    navChain[i].navigation = automatic;
                }
                return;
            }

            Navigation aboveNav = navAbove.navigation;
            aboveNav.selectOnDown = navChain[1];
            navAbove.navigation = aboveNav;
            for (int i = 1; i < navChain.Count; i++)
            {
                Navigation nav = navChain[i].navigation;
                nav.mode = Navigation.Mode.Explicit;
                nav.selectOnUp = navChain[i - 1];
                nav.selectOnDown = i + 1 < navChain.Count ? navChain[i + 1] : navBelow;
                nav.selectOnLeft = null;
                nav.selectOnRight = null;
                navChain[i].navigation = nav;
            }
            if (belowLinksUp)
            {
                Navigation belowNav = navBelow.navigation;
                belowNav.selectOnUp = navChain[navChain.Count - 1];
                navBelow.navigation = belowNav;
            }
        }

        private static void AddIfShown(Selectable selectable, GameObject row)
        {
            if (selectable != null && row != null && row.activeSelf) navChain.Add(selectable);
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
