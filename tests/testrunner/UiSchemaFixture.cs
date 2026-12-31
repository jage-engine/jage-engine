// The schema of the UI markup under the .NET SDK's own schema validator (manual 13, "The words of a screen").
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Xml;
using System.Xml.Schema;
using Jage.Testing;

namespace RunnerFixture
{
    public class UiSchemaMarkup
    {
        private static string Named(string variable) => Environment.GetEnvironmentVariable(variable) is { Length: > 0 } value ? value : throw new InvalidOperationException(variable + " is not set");

        private static readonly XmlSchemaSet Schemas = Compile();
        private static XmlSchemaSet Compile()
        {
            var set = new XmlSchemaSet { XmlResolver = null };
            set.ValidationEventHandler += (_, e) => throw new InvalidDataException("the schema itself: " + e.Message);
            foreach (string file in new[] { "jage-ui.xsd", "jage-ui-plain.xsd" })
                using (var reader = XmlReader.Create(Path.Combine(Named("JAGE_TEST_UI_SCHEMA"), file)))
                    set.Add(null, reader);
            set.Compile();
            return set;
        }

        // what the validator says about one markup, with its lines
        private static List<string> Problems(string text)
        {
            var found = new List<string>();
            var settings = new XmlReaderSettings { ValidationType = ValidationType.Schema, Schemas = Schemas, XmlResolver = null };
            settings.ValidationFlags |= XmlSchemaValidationFlags.ReportValidationWarnings | XmlSchemaValidationFlags.ProcessIdentityConstraints;
            settings.ValidationEventHandler += (_, e) => found.Add(e.Exception.LineNumber + ":" + e.Exception.LinePosition + ": " + e.Message);
            using var reader = XmlReader.Create(new StringReader(text), settings);
            while (reader.Read()) { }
            return found;
        }

        private static bool IsMarkup(string file)
        {
            using var reader = new XmlTextReader(file) { Namespaces = false, XmlResolver = null };  // a manifest fragment names a prefix it does not declare
            return reader.MoveToContent() == XmlNodeType.Element && reader.LocalName is "UI" or "UXML" or "VisualElement";
        }

        [Test]
        public void EveryScreenOfTheTemplatesAndTheTestProjectsIsValid()
        {
            var files = Named("JAGE_TEST_UI_MARKUP").Split(',').SelectMany(folder => Directory.EnumerateFiles(folder, "*.*xml", SearchOption.AllDirectories))
                .Where(f => Path.GetExtension(f) is ".xml" or ".uxml").Where(IsMarkup).Order(StringComparer.Ordinal).ToList();
            var problems = files.SelectMany(f => Problems(File.ReadAllText(f)).Select(p => f + ":" + p)).ToList();
            Expect.Equal("", string.Join("\n", problems));
            Expect.True(files.Any(f => f.Contains("templates")) && files.Any(f => f.Contains("testgame")) && files.Count >= 25, "found only " + files.Count + " screens");
        }

        private static readonly (string Body, string Says)[] Mistakes =
        {
            ("<Lable text=\"a\"/>", "Lable"),
            ("<Label txt=\"a\"/>", "txt"),
            ("<Label value=\"3\"/>", "value"),
            ("<Button enabled=\"yes\"/>", "enabled"),
            ("<Button name=\"menu.play\"/>", "name"),
            ("<Slider low=\"a\"/>", "low"),
            ("<NumberField decimal-places=\"1.5\"/>", "decimal-places"),
            ("<VisualElement picking=\"off\"/>", "picking"),
            ("<InputPrompt device-class=\"joystick\"/>", "device-class"),
            ("<InputGlyph glyph=\"key/e pad/sauth\"/>", "glyph"),
            ("<Label><Button/></Label>", "Label"),
            ("<Template><Label/></Template>", "name"),
            ("<Instance/>", "template"),
            ("<Template name=\"card\"><Label/></Template><Instance template=\"crad\"/>", "crad"),
            ("<Template name=\"card\"/><Template name=\"card\"/>", "card"),
            ("<Style href=\"a.uss\"/>", "href"),
            ("<UI/>", "UI"),
            ("<VisualElement><Tog/></VisualElement>", "Tog"),
        };

        [Test]
        public void EveryPlantedMistakeIsRefusedAtItsLine()
        {
            foreach (string root in new[] { "<UI xmlns=\"urn:jage:ui\">", "<UI>" })
                foreach (var (body, says) in Mistakes)
                {
                    var found = Problems(root + "\n<Label name=\"title\" text=\"x\"/>\n" + body + "</UI>");
                    Expect.True(found.Count > 0 && found.All(p => p.StartsWith("3:", StringComparison.Ordinal)) && found.Any(p => p.Contains(says)), body + " gives " + string.Join(" | ", found));
                }
        }

        [Test]
        public void WhatTheEngineTakesIsNoMistake()
        {
            const string body = "\n<Style src=\"a.uss\"/>\n<Template name=\"card.big\"><Label text=\"a\"/></Template>\n<Instance template=\"card.big\" class=\"left\"/>\n"
                + "<Button name=\"go\" text=\"Go\" enabled=\"false\" focusable=\"true\" style=\"color: red\"/>\n<Slider low=\"-1.5\" high=\".5\" value=\"0\"/>\n<Label>Some text</Label>\n";
            foreach (string root in new[] { "UI xmlns=\"urn:jage:ui\"", "UXML xmlns=\"urn:jage:ui\"", "UI", "UXML" })
                Expect.Equal("", string.Join("\n", Problems("<" + root + ">" + body + "</" + root.Split(' ')[0] + ">")));
        }
    }
}
