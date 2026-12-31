// System.Security.Cryptography against known answers, once per process (manual 22, "Android": there it is the system's own, reached through Java).
using System;
using System.Security.Cryptography;
using System.Text;
using Jage;

namespace TestGame
{
    internal static class CryptoAnswers
    {
        // FIPS 180 and RFC 1321 "abc", RFC 2202's shape with a SHA-256 key, NIST SP 800-38A F.2.1 block 1
        private const string Sha1Abc = "a9993e364706816aba3e25717850c26c9cd0d89d";
        private const string Sha256Abc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        private const string Md5Abc = "900150983cd24fb0d6963f7d28e17f72";
        private const string HmacFox = "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8";
        private const string AesCbcBlock = "7649abac8119b246cee98e9b12e9197d";

        private static void AskBrowser()
        {
            byte[] abc = Encoding.ASCII.GetBytes("abc");
            string sha1;
            using (SHA1 hash = SHA1.Create()) sha1 = Convert.ToHexStringLower(hash.ComputeHash(abc));
            string sha256 = Convert.ToHexStringLower(SHA256.HashData(abc));
            string hmac = Convert.ToHexStringLower(HMACSHA256.HashData(Encoding.ASCII.GetBytes("key"), Encoding.ASCII.GetBytes("The quick brown fox jumps over the lazy dog")));
            byte[] first = new byte[70000], second = new byte[70000];
            RandomNumberGenerator.Fill(first);
            RandomNumberGenerator.Fill(second);
            bool random = !first.AsSpan().SequenceEqual(second) && first.AsSpan(65536).IndexOfAnyExcept((byte)0) >= 0;
            bool ok = sha1 == Sha1Abc && sha256 == Sha256Abc && hmac == HmacFox && random;
            string line = "crypto from C# in the browser: SHA1(abc) " + sha1 + ", SHA256(abc) " + sha256 + ", HMACSHA256 " + hmac + ", RandomNumberGenerator 2 x 70000 bytes "
                + (random ? "differ" : "repeat") + (ok ? ": match" : ": mismatch");
            if (ok) Log.Info("testgame", line);
            else Log.Error("testgame", line);
        }

        public static void Ask()
        {
            // an Android executable started without the activity has no Java VM, and .NET's cryptography there is Java's
            if (OperatingSystem.IsAndroid() && !Java.Available)
            {
                Log.Info("testgame", "crypto from C#: not without a Java VM");
                return;
            }
            // .NET's browser runtime has SHA, HMAC and the random source, no MD5 and no AES (manual 22, "C# in the browser")
            if (OperatingSystem.IsBrowser())
            {
                AskBrowser();
                return;
            }
            try
            {
                byte[] abc = Encoding.ASCII.GetBytes("abc");
                string sha1;
                using (SHA1 hash = SHA1.Create()) sha1 = Convert.ToHexStringLower(hash.ComputeHash(abc));
                string sha256 = Convert.ToHexStringLower(SHA256.HashData(abc));
                string md5 = Convert.ToHexStringLower(MD5.HashData(abc));
                string hmac = Convert.ToHexStringLower(HMACSHA256.HashData(Encoding.ASCII.GetBytes("key"), Encoding.ASCII.GetBytes("The quick brown fox jumps over the lazy dog")));
                byte[] plain = Convert.FromHexString("6bc1bee22e409f96e93d7e117393172a");
                byte[] iv = Convert.FromHexString("000102030405060708090a0b0c0d0e0f");
                string aes;
                bool back;
                using (Aes cipher = Aes.Create())
                {
                    cipher.Key = Convert.FromHexString("2b7e151628aed2a6abf7158809cf4f3c");
                    byte[] sealedBlock = cipher.EncryptCbc(plain, iv, PaddingMode.None);
                    aes = Convert.ToHexStringLower(sealedBlock);
                    back = cipher.DecryptCbc(sealedBlock, iv, PaddingMode.None).AsSpan().SequenceEqual(plain);
                }
                byte[] first = new byte[32], second = new byte[32];
                RandomNumberGenerator.Fill(first);
                RandomNumberGenerator.Fill(second);
                bool random = !first.AsSpan().SequenceEqual(second) && first.AsSpan().IndexOfAnyExcept((byte)0) >= 0;
                bool ok = sha1 == Sha1Abc && sha256 == Sha256Abc && md5 == Md5Abc && hmac == HmacFox && aes == AesCbcBlock && back && random;
                string line = "crypto from C#: SHA1(abc) " + sha1 + ", SHA256(abc) " + sha256 + ", MD5(abc) " + md5 + ", HMACSHA256 " + hmac + ", AES-128-CBC " + aes
                    + (back ? " and back" : " not back") + ", RandomNumberGenerator 2 x 32 bytes " + (random ? "differ" : "repeat") + (ok ? ": match" : ": mismatch");
                if (ok) Log.Info("testgame", line);
                else Log.Error("testgame", line);
            }
            catch (PlatformNotSupportedException e)
            {
                Log.Info("testgame", "crypto from C#: not on this platform (" + e.Message + ")");
            }
            catch (CryptographicException e)
            {
                Log.Error("testgame", "crypto from C#: failed (" + e.Message + ")");
            }
        }
    }
}
