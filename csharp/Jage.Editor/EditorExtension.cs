// source: own, manual 14 "Editor code"
using System;

namespace Jage.Editor
{
    /// <summary>Names an extension of the editor: a class of the project's editor folder that derives from <see cref="EditorExtension"/>.</summary>
    [AttributeUsage(AttributeTargets.Class, Inherited = false)]
    public sealed class EditorExtensionAttribute : Attribute
    {
        /// <summary>The name is what the editor shows and what its commands take; it is unique in the project.</summary>
        public EditorExtensionAttribute(string name) { Name = name; }

        /// <summary>The name the editor shows.</summary>
        public string Name { get; }
    }

    /// <summary>Code that lives in the editor while the project is open and not playing. Every build of the scripts ends it and starts a new instance.</summary>
    public abstract class EditorExtension
    {
        /// <summary>Called once after the editor loaded the code, on the editor's main thread.</summary>
        public virtual void Start(EditorContext context) { }

        /// <summary>Called once before the code is unloaded: by the next build, by Play and when the project closes.</summary>
        public virtual void Stop(EditorContext context) { }
    }

    /// <summary>What the editor gives an extension with each call.</summary>
    public sealed partial class EditorContext
    {
        internal EditorContext(string projectFolder) { ProjectFolder = projectFolder; }

        /// <summary>The full path of the open project's folder, with forward slashes.</summary>
        public string ProjectFolder { get; }
    }
}
