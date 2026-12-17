# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.16.5"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.5/glowlang-macos-arm64.tar.gz"
      sha256 "5ecc22fa25edf15d4c95c89995b14b06171adaa2ce3b1c6dce30866c047992d4"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.5/glowlang-macos-x64.tar.gz"
      sha256 "bcea58930ea0291b0930e36e116a55e9a7c9356c64e952b5a1b319da944f3762"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.5/glowlang-linux-x64.tar.gz"
    sha256 "d0ded83fa45d9556e08f2238945e89523b42b5f4c5ccff18d49ad4f6078a6d8b"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    # glowlang build --c links with these, looked up next to glowlang.
    libexec.install "libglowlang.a", "glowlang_embed.h"
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
