# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.17.2"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.2/glowlang-macos-arm64.tar.gz"
      sha256 "849c4355995ffd584d8e3b62b7f3567ed283f2b945e5dee311ddb120fae26de2"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.2/glowlang-macos-x64.tar.gz"
      sha256 "7cfb339cc93aa2c7ff800f0f313e526e2d9cc7651fdbaf7dbb676b8229c8674f"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.17.2/glowlang-linux-x64.tar.gz"
    sha256 "f9c8e7e55b918f1d6cce49b8c19fff5cd9a947aa7cf95ccc9a2055a77467cb23"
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
