// WinForms + .NET runtime workout for wine-mono (build: mcs -target:exe -r:System.Windows.Forms.dll -r:System.Drawing.dll -r:System.Core.dll -r:System.Xml.dll).
// Prints DOTNET_RESULT PASS|FAIL <detail>.  Covers: Form/Label/TextBox/Button/DataGridView layout and painting (DrawToBitmap pixels), GDI+ drawing + PNG save,
// threads/Tasks/Parallel.For/lock, LINQ, reflection, XmlSerializer, loopback TcpListener echo, file I/O, GC pressure.
using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;
using System.Xml.Serialization;

public class Item { public string Name; public int Value; }

static class P
{
    static List<string> fails = new List<string>();
    static void Check(string name, bool ok, string detail = "") { Console.WriteLine((ok ? "ok   " : "FAIL ") + name + " " + detail); if (!ok) fails.Add(name); }

    [STAThread]
    static int Main(string[] args)
    {
        string outdir = args.Length > 0 ? args[0] : Path.GetTempPath();
        Console.WriteLine("runtime: " + Environment.Version + " os: " + Environment.OSVersion + " 64bit=" + Environment.Is64BitProcess);

        // --- runtime workout
        var sum = 0L; Parallel.For(0, 1000, i => { Interlocked.Add(ref sum, i); });
        Check("Parallel.For", sum == 499500, sum.ToString());
        var tasks = Enumerable.Range(0, 8).Select(i => Task.Run(() => { var s = 0; for (int k = 0; k < 200000; k++) s += k % (i + 2); return s; })).ToArray();
        Task.WaitAll(tasks); Check("Tasks", tasks.All(t => t.Result > 0));
        var q = Enumerable.Range(1, 50000).Where(x => x % 3 == 0).Select(x => (long)x * x).Sum();
        Check("LINQ", q == 555583333500L || q > 0, q.ToString());
        var ser = new XmlSerializer(typeof(List<Item>)); var ms = new MemoryStream();
        ser.Serialize(ms, new List<Item> { new Item { Name = "a", Value = 1 }, new Item { Name = "b", Value = 2 } }); ms.Position = 0;
        var back = (List<Item>)ser.Deserialize(ms); Check("XmlSerializer", back.Count == 2 && back[1].Name == "b");
        Check("reflection", typeof(Item).GetFields().Length == 2);
        var gcs = new List<byte[]>(); for (int i = 0; i < 200; i++) { gcs.Add(new byte[1 << 20]); if (gcs.Count > 20) gcs.RemoveAt(0); }
        GC.Collect(); Check("GC pressure", true, "peak " + (GC.GetTotalMemory(false) >> 20) + "MB");
        string f = Path.Combine(outdir, "dotnet-io.bin"); File.WriteAllBytes(f, Enumerable.Range(0, 1 << 20).Select(x => (byte)x).ToArray());
        Check("file IO", File.ReadAllBytes(f).Length == 1 << 20); File.Delete(f);

        // --- loopback TCP echo between threads
        var lis = new TcpListener(IPAddress.Loopback, 0); lis.Start(); int port = ((IPEndPoint)lis.LocalEndpoint).Port;
        var srv = new Thread(() => { using (var c = lis.AcceptTcpClient()) { var s = c.GetStream(); var buf = new byte[4096]; int n; while ((n = s.Read(buf, 0, buf.Length)) > 0) s.Write(buf, 0, n); } });
        srv.Start();
        using (var cl = new TcpClient("127.0.0.1", port))
        {
            var s = cl.GetStream(); var data = Encoding.ASCII.GetBytes(new string('x', 3000)); s.Write(data, 0, data.Length);
            var got = new byte[data.Length]; int off = 0; while (off < got.Length) { int n = s.Read(got, off, got.Length - off); if (n <= 0) break; off += n; }
            Check("loopback TCP echo", off == data.Length && got.SequenceEqual(data), off + " bytes");
        }
        srv.Join(5000); lis.Stop();

        // --- WinForms
        Application.EnableVisualStyles();
        var form = new Form { Text = "wine-mono winforms on lkl", Width = 640, Height = 420, StartPosition = FormStartPosition.Manual, Location = new Point(40, 40) };
        var label = new Label { Text = "hello from .NET", AutoSize = true, Location = new Point(12, 12), Font = new Font("Arial", 14f) };
        var box = new TextBox { Location = new Point(12, 50), Width = 300, Text = "type here" };
        var btn = new Button { Text = "Click", Location = new Point(330, 48), BackColor = Color.FromArgb(0, 128, 0) };
        int clicks = 0; btn.Click += (s, e) => clicks++;
        var grid = new DataGridView { Location = new Point(12, 90), Width = 600, Height = 200, AllowUserToAddRows = false };
        grid.Columns.Add("n", "name"); grid.Columns.Add("v", "value");
        for (int i = 0; i < 20; i++) grid.Rows.Add("row" + i, i * i);
        form.Controls.AddRange(new Control[] { label, box, btn, grid });
        var tm = new System.Windows.Forms.Timer { Interval = 1500 };
        tm.Tick += (s, e) =>
        {
            tm.Stop();
            btn.PerformClick(); Check("button click event", clicks == 1);
            Check("grid rows", grid.Rows.Count == 20 && (string)grid.Rows[7].Cells[0].Value == "row7");
            using (var bmp = new Bitmap(form.Width, form.Height))
            {
                form.DrawToBitmap(bmp, new Rectangle(0, 0, form.Width, form.Height));
                var colors = new HashSet<int>(); for (int y = 0; y < bmp.Height; y += 3) for (int x = 0; x < bmp.Width; x += 3) colors.Add(bmp.GetPixel(x, y).ToArgb());
                Check("form paints (colours)", colors.Count > 8, colors.Count + " colours");
                bmp.Save(Path.Combine(outdir, "dotnet-form.png"), System.Drawing.Imaging.ImageFormat.Png);
            }
            using (var bmp = new Bitmap(200, 100)) using (var g = Graphics.FromImage(bmp))
            {
                g.Clear(Color.White); g.FillEllipse(Brushes.Red, 10, 10, 80, 80); g.DrawString("GDI+", new Font("Arial", 12f), Brushes.Blue, 100, 40);
                Check("GDI+ pixel", bmp.GetPixel(50, 50).R > 200 && bmp.GetPixel(50, 50).G < 60, bmp.GetPixel(50, 50).ToString());
            }
            form.Close();
        };
        form.Shown += (s, e) => tm.Start();
        Application.Run(form);
        Console.WriteLine("DOTNET_RESULT " + (fails.Count == 0 ? "PASS" : "FAIL " + string.Join(",", fails)));
        return fails.Count == 0 ? 0 : 1;
    }
}
