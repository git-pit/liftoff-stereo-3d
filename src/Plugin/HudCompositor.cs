using UnityEngine;

namespace LiftoffStereo3D
{
    /// <summary>
    /// Draws the window-sized HUD over a full-resolution eye image, for when the game window isn't
    /// one eye's size (an XR Resolution larger than the window could take). The HUD must render at
    /// the window's size, where it lays out; the eye keeps its own resolution.
    ///
    /// The HUD texture first gets the eye's 3D image (so it is also what the monitor shows); its
    /// alpha is then cleared, the overlay cameras draw the HUD into it, which leaves alpha where the
    /// HUD covers; at submit that texture is drawn over the eye with ordinary alpha blending. Opaque
    /// HUD parts come out exactly; see-through parts a little fainter (their alpha builds up as the
    /// UI shader blends it). Only Unity's built-in shaders are used: no shader can be compiled at run time.
    ///
    /// In immersive mode the HUD texture holds the part of the eye's image under the HUD panel, and
    /// is drawn onto that panel's corners in the eye (DrawOnto), with mipmaps: the panel is usually
    /// much smaller in the eye than the window.
    /// </summary>
    internal static class HudCompositor
    {
        private static Material clearAlpha, over;
        private static bool initialized;

        /// <summary>Whether the materials exist (built-in shaders found); checked once.</summary>
        public static bool Ready
        {
            get
            {
                if (!initialized) Initialize();
                return clearAlpha != null && over != null;
            }
        }

        private static void Initialize()
        {
            initialized = true;
            Shader colored = Shader.Find("Hidden/Internal-Colored");
            if (colored != null)
            {
                // Multiplies what is there by (1, 1, 1, 0): keeps the colour, clears alpha.
                clearAlpha = new Material(colored) { name = "Stereo3D HUD alpha clear", hideFlags = HideFlags.HideAndDontSave };
                clearAlpha.SetInt("_SrcBlend", (int)UnityEngine.Rendering.BlendMode.Zero);
                clearAlpha.SetInt("_DstBlend", (int)UnityEngine.Rendering.BlendMode.SrcColor);
                clearAlpha.SetInt("_Cull", (int)UnityEngine.Rendering.CullMode.Off);
                clearAlpha.SetInt("_ZWrite", 0);
                clearAlpha.SetInt("_ZTest", (int)UnityEngine.Rendering.CompareFunction.Always);
            }
            Material ui = Canvas.GetDefaultCanvasMaterial();
            if (ui != null)
            {
                over = new Material(ui) { name = "Stereo3D HUD over eye", hideFlags = HideFlags.HideAndDontSave };
                over.SetVector("_TextureSampleAdd", Vector4.zero);  // the UI sets it for font textures; the HUD texture is sampled as is
            }
            if (clearAlpha == null || over == null)
            {
                Plugin.Log.LogWarning("HUD compositing is unavailable (" + (colored == null ? "Hidden/Internal-Colored" : "the UI default material") +
                                      " is missing); with a game window smaller than the XR Resolution, each eye is scaled from the window-sized image.");
            }
        }

        /// <summary>Clears hud's alpha, keeping its colour. Call after the 3D image is copied in, before the HUD draws.</summary>
        public static void ClearAlpha(RenderTexture hud)
        {
            RenderTexture.active = hud;
            clearAlpha.SetPass(0);
            DrawQuad(new Color(1f, 1f, 1f, 0f), false);
        }

        /// <summary>Draws hud over eye (already holding the full-resolution 3D image), flipped vertically if asked.</summary>
        public static void DrawOver(RenderTexture hud, RenderTexture eye, bool flip)
        {
            RenderTexture.active = eye;
            over.mainTexture = hud;
            over.SetPass(0);
            DrawQuad(Color.white, flip);
        }

        /// <summary>
        /// Draws hud onto a quad of eye (already holding the 3D image) with the given corners (bottom
        /// left, top left, top right, bottom right, 0..1 of the unflipped image, v up), flipped
        /// vertically with the eye if asked. Generates hud's mipmaps first.
        /// </summary>
        public static void DrawOnto(RenderTexture hud, RenderTexture eye, Vector2[] corners, bool flip)
        {
            hud.GenerateMips();
            RenderTexture.active = eye;
            over.mainTexture = hud;
            over.SetPass(0);
            GL.PushMatrix();
            GL.LoadOrtho();
            GL.Begin(GL.QUADS);
            GL.Color(Color.white);
            // A flipped eye image has each point (u, v) at (u, 1 - v); the HUD's texture follows its corners.
            Corner(corners[0], 0f, 0f, flip);
            Corner(corners[1], 0f, 1f, flip);
            Corner(corners[2], 1f, 1f, flip);
            Corner(corners[3], 1f, 0f, flip);
            GL.End();
            GL.PopMatrix();
        }

        private static void Corner(Vector2 position, float u, float v, bool flip)
        {
            GL.TexCoord2(u, v);
            GL.Vertex3(position.x, flip ? 1f - position.y : position.y, 0f);
        }

        private static void DrawQuad(Color color, bool flip)
        {
            float bottom = flip ? 1f : 0f, top = flip ? 0f : 1f;
            GL.PushMatrix();
            GL.LoadOrtho();
            GL.Begin(GL.QUADS);
            GL.Color(color);
            GL.TexCoord2(0f, bottom); GL.Vertex3(0f, 0f, 0f);
            GL.TexCoord2(0f, top); GL.Vertex3(0f, 1f, 0f);
            GL.TexCoord2(1f, top); GL.Vertex3(1f, 1f, 0f);
            GL.TexCoord2(1f, bottom); GL.Vertex3(1f, 0f, 0f);
            GL.End();
            GL.PopMatrix();
        }
    }
}
