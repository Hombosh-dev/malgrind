import { describe, expect, it } from 'vitest';
import { boardTitle, classifyDrop, parseGithub, sourceLabel } from './projects';

describe('classifyDrop', () => {
  it('takes a plain path for a project folder', () => {
    expect(classifyDrop(['/home/me/firmware'])).toEqual({ kind: 'folder', path: '/home/me/firmware' });
    expect(classifyDrop(['/home/me/esp32.v2'])).toEqual({ kind: 'folder', path: '/home/me/esp32.v2' }); // dots are fine in a folder name
  });
  it('recognises a firmware ELF in any case', () => {
    expect(classifyDrop(['/x/firmware.elf'])).toEqual({ kind: 'elf', path: '/x/firmware.elf' });
    expect(classifyDrop(['/x/FIRMWARE.ELF']).kind).toBe('elf');
  });
  it('asks to unpack an archive, and refuses several items or none', () => {
    expect(classifyDrop(['/x/proj.zip'])).toMatchObject({ kind: 'unsupported', why: expect.stringContaining('unpack') });
    expect(classifyDrop(['/a', '/b']).kind).toBe('unsupported');
    expect(classifyDrop([]).kind).toBe('unsupported');
  });
});

describe('parseGithub', () => {
  it('reads the repository name from accepted repository forms', () => {
    expect(parseGithub('https://github.com/Hombosh-dev/mcu-flamegraph')).toBe('mcu-flamegraph');
    expect(parseGithub('https://github.com/o/r.git')).toBe('r');
    expect(parseGithub('https://github.com/o/r.git/')).toBe('r');
    expect(parseGithub('  https://github.com/o/r/  ')).toBe('r');
    expect(parseGithub('  https://github.com/o/r.js  \n')).toBe('r.js');
    expect(parseGithub('https://github.com/o/my_repo-2.0')).toBe('my_repo-2.0');
    const maxLen = 'a'.repeat(100);
    expect(parseGithub(`https://github.com/${maxLen}/${maxLen}`)).toBe(maxLen);
  });
  it('refuses everything that is not a repository link (matching C++ parse_github_url)', () => {
    const tooLong = 'a'.repeat(101);
    for (const bad of [
      '',
      'github.com/o/r',
      'http://github.com/o/r',
      'https://gitlab.com/o/r',
      'https://github.com.evil.com/o/r',
      'https://github.com/o',
      'https://github.com/o/',
      'https://github.com//r',
      'https://github.com/o/r//',
      'https://github.com/o/r/tree/main',
      'https://github.com/o/r/blob/main/README.md',
      'https://github.com/o/.',
      'https://github.com/o/..',
      'https://github.com/o/.git',
      'https://github.com/o/.hidden',
      'https://github.com/o/a..b',
      'https://github.com/-o/r',
      'https://github.com/o-/r',
      'https://github.com/o/-r',
      'https://github.com/o_1/r',
      'https://github.com/o.1/r',
      `https://github.com/${tooLong}/r`,
      `https://github.com/o/${tooLong}`,
      'file:///etc/passwd',
      'ext::sh -c touch% /tmp/x',
      'ssh://git@github.com/o/r',
      'git@github.com:o/r.git',
      '--upload-pack=touch /tmp/x',
      'https://github.com/o/r --upload-pack=x',
      'https://github.com/o/r\nx',
      'https://github.com/o/r?x=1',
      'https://github.com/o/r#readme',
      'https://user:pw@github.com/o/r',
    ])
      expect(parseGithub(bad), bad).toBeNull();
  });
});

describe('labels', () => {
  it('names where a project comes from', () => {
    expect(sourceLabel({ source: 'folder' })).toBe('Folder');
    expect(sourceLabel({ source: 'git' })).toBe('GitHub');
    expect(sourceLabel({ source: 'none' })).toBe('No code');
  });
  it('titles a tile by its device title or name, never by a chip it cannot know', () => {
    expect(boardTitle({ title: 'WCH CH340/CH343 USB-UART', name: 'usbserial-1' })).toBe('WCH CH340/CH343 USB-UART');
    expect(boardTitle({ title: '', name: 'usbserial-1' })).toBe('usbserial-1');
    expect(boardTitle({ title: '', name: '' })).toBe('Serial device');
  });
});
